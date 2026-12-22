#include "edwin-ext.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

namespace edwin {

static constexpr auto MIN_SIZE = 10;
static constexpr auto MAX_SIZE = 10000;

// X11 doesn't say when the user has finished resizing a window. It's taken to be when the size hasn't changed for this
// long.
static constexpr auto RESIZE_SETTLE_TIME = std::chrono::milliseconds{150};

struct window {
	Window xwindow = 0;                // 0 if something other than edwin destroyed it.
	edwin::resizable resizable;
	edwin::size size;                  // The size it should be: the last one it was given by set() or by the user.
	edwin::size actual_size;           // The size it was when the X server last told us.
	unsigned long resize_serial = 0;   // The last request to resize it. Sizes reported from before that are out of date.
	std::optional<std::chrono::steady_clock::time_point> user_resized_at; // Set until on_resized is called for it.
	std::optional<edwin::position> position; // Not set if it's left to the window manager.
	bool visible            = false;
	Window owner            = 0;
	bool owner_gone_pending = false;   // The owner was already gone when it was set. on_owner_gone is still to be called.
	fn::on_window_closed on_closed;
	fn::on_window_resized on_resized;
	fn::on_window_resizing on_resizing;
	fn::on_scale_changed on_scale_changed;
	fn::on_owner_gone on_owner_gone;
};

struct atoms {
	Atom net_wm_icon;
	Atom net_wm_name;
	Atom net_wm_state;
	Atom net_wm_state_skip_taskbar;
	Atom resource_manager;
	Atom utf8_string;
	Atom wm_delete_window;
	Atom wm_protocols;
};

struct entry {
	Window xwindow;
	window* wnd;
};

static std::vector<entry> window_list_;
static bool app_schedule_stop_ = false;

// The connection to the X server. It's opened the first time it's needed. If that fails (DISPLAY isn't set, or the
// server can't be reached) then it's tried again the next time a window is created, but not in process_messages(),
// which is called far too often for that. (Like the rest of edwin, this is only used from one thread.)
static Display* xdisplay_ = nullptr;
static bool xdisplay_tried_ = false;
static atoms atoms_ = {};

// The desktop's scale (see get_scale), as it was when it was last looked at.
static edwin::scale scale_;

// While one of these exists, an X error is recorded instead of ending the process (which is what Xlib does with one by
// default.) It's for requests which can fail through no fault of ours, e.g. because they're about a window which belongs
// to another process. The handler is shared by the whole process, so it's only replaced for as long as it's needed.
struct error_trap {
	error_trap(Display* xdisplay) : xdisplay_{xdisplay} {
		XSync(xdisplay_, False); // Errors from earlier requests aren't ours.
		failed_ = false;
		old_handler_ = XSetErrorHandler([](Display*, XErrorEvent*) { failed_ = true; return 0; });
	}
	~error_trap() {
		XSync(xdisplay_, False);
		XSetErrorHandler(old_handler_);
	}
	error_trap(const error_trap&) = delete;
	error_trap& operator=(const error_trap&) = delete;
	[[nodiscard]] auto failed() const -> bool {
		XSync(xdisplay_, False);
		return failed_;
	}
private:
	Display* xdisplay_;
	XErrorHandler old_handler_;
	static inline bool failed_ = false;
};

// The DPI which is a scale of 1.
static constexpr auto STANDARD_DPI = 96.0;

// The value of Xft.dpi in the X resources (the text of the root window's RESOURCE_MANAGER property, which is what xrdb
// sets), if it's there and makes sense. Each resource is on a line of its own, as "name:<whitespace>value". If it's
// there more than once, the last one counts (as it would in an X resource database.)
static
auto parse_xft_dpi(std::string_view resources) -> std::optional<double> {
	static constexpr std::string_view NAME = "Xft.dpi:";
	std::optional<double> out;
	while (!resources.empty()) {
		const auto end  = resources.find('\n');
		auto line       = resources.substr(0, end);
		resources       = end == std::string_view::npos ? std::string_view{} : resources.substr(end + 1);
		if (!line.starts_with(NAME)) {
			continue;
		}
		line.remove_prefix(NAME.size());
		while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
			line.remove_prefix(1);
		}
		double dpi = 0.0;
		const auto [ptr, ec] = std::from_chars(line.data(), line.data() + line.size(), dpi);
		out = ec == std::errc{} && std::isfinite(dpi) && dpi > 0.0 ? std::optional{dpi} : std::nullopt;
	}
	return out;
}

// The desktop's scale, as the X server has it now. (Not XResourceManagerString, which is what it was when the display
// was opened.)
static
auto read_scale(Display* xdisplay) -> edwin::scale {
	const auto root     = DefaultRootWindow(xdisplay);
	const auto property = atoms_.resource_manager;
	Atom type           = None;
	int format          = 0;
	unsigned long count = 0;
	unsigned long after = 0;
	unsigned char* data = nullptr;
	auto out = edwin::scale{};
	if (XGetWindowProperty(xdisplay, root, property, 0, 1 << 20, False, XA_STRING, &type, &format, &count, &after, &data) == Success && data) {
		if (type == XA_STRING && format == 8) {
			if (const auto dpi = parse_xft_dpi({reinterpret_cast<const char*>(data), count})) {
				out.value = float(*dpi / STANDARD_DPI);
			}
		}
		XFree(data);
	}
	return out;
}

static
auto open_xdisplay() -> Display* {
	if (!xdisplay_) {
		xdisplay_       = XOpenDisplay(nullptr);
		xdisplay_tried_ = true;
		if (xdisplay_) {
			const auto atom = [](const char* name) { return XInternAtom(xdisplay_, name, False); };
			atoms_.net_wm_icon               = atom("_NET_WM_ICON");
			atoms_.net_wm_name               = atom("_NET_WM_NAME");
			atoms_.net_wm_state              = atom("_NET_WM_STATE");
			atoms_.net_wm_state_skip_taskbar = atom("_NET_WM_STATE_SKIP_TASKBAR");
			atoms_.resource_manager          = atom("RESOURCE_MANAGER");
			atoms_.utf8_string               = atom("UTF8_STRING");
			atoms_.wm_delete_window          = atom("WM_DELETE_WINDOW");
			atoms_.wm_protocols              = atom("WM_PROTOCOLS");
			// To hear when the X resources change (see on_property_notify.)
			XSelectInput(xdisplay_, DefaultRootWindow(xdisplay_), PropertyChangeMask);
			scale_ = read_scale(xdisplay_);
		}
	}
	return xdisplay_;
}

static
auto get_xdisplay() -> Display* {
	if (!xdisplay_tried_) {
		return open_xdisplay();
	}
	return xdisplay_;
}

static
auto get_window(Window xwindow) -> window* {
	for (const auto& entry : window_list_) {
		if (entry.xwindow == xwindow) {
			return entry.wnd;
		}
	}
	return nullptr;
}

// The windows there are now, to go through when callbacks are going to be called: a callback may destroy windows (its own
// or others), so each one has to be looked for again (with get_window) before it's used.
static
auto get_xwindows() -> std::vector<Window> {
	std::vector<Window> out;
	for (const auto& e : window_list_) {
		out.push_back(e.xwindow);
	}
	return out;
}

// Calls a window's callback, if there is one. (A copy of it, because it may replace itself or destroy the window.)
template <typename Fn, typename... Args> static
auto call(const Fn& callback, Args... args) -> void {
	if (const auto copy = callback; copy.fn) {
		copy.fn(args...);
	}
}

static
auto clamp(edwin::size size) -> edwin::size {
	return {std::clamp(size.width, MIN_SIZE, MAX_SIZE), std::clamp(size.height, MIN_SIZE, MAX_SIZE)};
}

static
auto update_size_hints(window* wnd) -> void {
	XSizeHints hints = {};
	hints.flags = PMinSize | PMaxSize;
	if (wnd->resizable.value) {
		hints.min_width  = MIN_SIZE;
		hints.min_height = MIN_SIZE;
		hints.max_width  = MAX_SIZE;
		hints.max_height = MAX_SIZE;
	}
	else {
		hints.min_width = hints.max_width = wnd->size.width;
		hints.min_height = hints.max_height = wnd->size.height;
	}
	if (wnd->position) {
		// Without this, the window manager chooses where the window goes when it's shown.
		hints.flags |= USPosition | PPosition;
		hints.x = wnd->position->x;
		hints.y = wnd->position->y;
	}
	XSetWMNormalHints(xdisplay_, wnd->xwindow, &hints);
}

// A window which is on the screen has to ask the window manager to change its state. Otherwise the property says what it
// should be when it's shown.
static
auto send_skip_taskbar(window* wnd) -> void {
	XEvent event = {};
	event.xclient.type         = ClientMessage;
	event.xclient.window       = wnd->xwindow;
	event.xclient.message_type = atoms_.net_wm_state;
	event.xclient.format       = 32;
	event.xclient.data.l[0]    = wnd->owner ? 1 : 0; // _NET_WM_STATE_ADD : _NET_WM_STATE_REMOVE
	event.xclient.data.l[1]    = long(atoms_.net_wm_state_skip_taskbar);
	event.xclient.data.l[3]    = 1; // It's from an ordinary application.
	XSendEvent(xdisplay_, DefaultRootWindow(xdisplay_), False, SubstructureNotifyMask | SubstructureRedirectMask, &event);
}

static
auto write_skip_taskbar(window* wnd) -> void {
	if (wnd->owner) { XChangeProperty(xdisplay_, wnd->xwindow, atoms_.net_wm_state, XA_ATOM, 32, PropModeReplace, reinterpret_cast<const unsigned char*>(&atoms_.net_wm_state_skip_taskbar), 1); }
	else            { XDeleteProperty(xdisplay_, wnd->xwindow, atoms_.net_wm_state); }
}

static
auto update_owner_hints(window* wnd) -> void {
	if (wnd->owner) { XSetTransientForHint(xdisplay_, wnd->xwindow, wnd->owner); }
	else            { XDeleteProperty(xdisplay_, wnd->xwindow, XA_WM_TRANSIENT_FOR); }
	if (wnd->visible) { send_skip_taskbar(wnd); }
	else              { write_skip_taskbar(wnd); }
	XFlush(xdisplay_);
}

// Our own windows, and the root window, already have the events selected that we need from them.
static
auto is_foreign(Window xwindow) -> bool {
	return !get_window(xwindow) && xwindow != DefaultRootWindow(xdisplay_);
}

// Asks to be told when an owner is destroyed. False if it already has been.
static
auto watch_owner(Window owner) -> bool {
	const auto trap = error_trap{xdisplay_};
	if (is_foreign(owner)) {
		XSelectInput(xdisplay_, owner, StructureNotifyMask);
	}
	else {
		XWindowAttributes attributes;
		XGetWindowAttributes(xdisplay_, owner, &attributes);
	}
	return !trap.failed();
}

static
auto unwatch_owner(Window owner) -> void {
	const auto in_use = std::any_of(window_list_.begin(), window_list_.end(), [owner](const entry& e) { return e.wnd->owner == owner; });
	if (in_use || !is_foreign(owner)) {
		return;
	}
	const auto trap = error_trap{xdisplay_};
	XSelectInput(xdisplay_, owner, NoEventMask);
}

auto create(window_config cfg) -> window* {
	const auto xdisplay = open_xdisplay();
	if (!xdisplay) {
		return nullptr;
	}
	auto wnd = std::make_unique<window>();
	const auto screen = DefaultScreen(xdisplay);
	wnd->size = wnd->actual_size = clamp(cfg.size);
	wnd->resizable = cfg.resizable;
	if (cfg.position.x != 0 || cfg.position.y != 0) {
		wnd->position = cfg.position;
	}
	{
		const auto trap = error_trap{xdisplay};
		wnd->xwindow = XCreateSimpleWindow(xdisplay, RootWindow(xdisplay, screen), cfg.position.x, cfg.position.y, wnd->size.width, wnd->size.height, 0, BlackPixel(xdisplay, screen), WhitePixel(xdisplay, screen));
		if (trap.failed()) {
			return nullptr;
		}
	}
	XSelectInput(xdisplay, wnd->xwindow, StructureNotifyMask);
	// Without this, the window manager closes the window by closing our connection to the X server, which ends the process.
	XSetWMProtocols(xdisplay, wnd->xwindow, &atoms_.wm_delete_window, 1);
	window_list_.push_back({wnd->xwindow, wnd.get()});
	set(wnd.get(), std::move(cfg.on_closed));
	set(wnd.get(), std::move(cfg.on_resized));
	set(wnd.get(), std::move(cfg.on_resizing));
	set(wnd.get(), std::move(cfg.on_scale_changed));
	set(wnd.get(), std::move(cfg.on_owner_gone));
	set(wnd.get(), cfg.icon);
	set(wnd.get(), cfg.resizable);
	set(wnd.get(), cfg.title);
	set(wnd.get(), cfg.owner);
	set(wnd.get(), cfg.visible);
	// The window's handle may be about to be used through another connection, so the server has to have made it by then.
	XSync(xdisplay, False);
	return wnd.release();
}

auto destroy(window* wnd) -> void {
	if (!wnd) { return; }
	auto match = [wnd](const entry& e) { return e.wnd == wnd; };
	window_list_.erase(std::remove_if(window_list_.begin(), window_list_.end(), match), window_list_.end());
	if (wnd->owner) {
		unwatch_owner(wnd->owner);
	}
	if (wnd->xwindow) {
		XDestroyWindow(xdisplay_, wnd->xwindow);
		XFlush(xdisplay_);
	}
	delete wnd;
}

auto get_native_handle(const window& w) -> native_handle {
	return native_handle{(void*)(w.xwindow)};
}

auto get_xwindow(const window& w) -> Window {
	return w.xwindow;
}

auto make_owner(Window xwindow) -> owner {
	return {xwindow, std::uint64_t(getpid())};
}

auto make_owner(const window& w) -> owner {
	return make_owner(w.xwindow);
}

auto get_scale(const window&) -> scale {
	return scale_;
}

auto set(window* wnd, edwin::icon icon) -> void {
	if (!wnd->xwindow) { return; }
	if (icon.size.width <= 0 || icon.size.height <= 0) {
		XDeleteProperty(xdisplay_, wnd->xwindow, atoms_.net_wm_icon);
		XFlush(xdisplay_);
		return;
	}
	const auto count = size_t(icon.size.width) * size_t(icon.size.height);
	if (icon.pixels.size() < count) {
		return;
	}
	std::vector<unsigned long> icon_data;
	icon_data.reserve(2 + count);
	icon_data.push_back(icon.size.width);
	icon_data.push_back(icon.size.height);
	for (const auto& pixel : icon.pixels.first(count)) {
		auto value = 0ul;
		value |= (unsigned long)(pixel.a); value <<= 8;
		value |= (unsigned long)(pixel.r); value <<= 8;
		value |= (unsigned long)(pixel.g); value <<= 8;
		value |= (unsigned long)(pixel.b);
		icon_data.push_back(value);
	}
	XChangeProperty(xdisplay_, wnd->xwindow, atoms_.net_wm_icon, XA_CARDINAL, 32, PropModeReplace, reinterpret_cast<const unsigned char*>(icon_data.data()), int(icon_data.size()));
	XFlush(xdisplay_);
}

auto set(window* wnd, edwin::owner owner) -> void {
	if (!wnd->xwindow) { return; }
	wnd->owner_gone_pending = false;
	auto new_owner = Window(owner.window);
	if (new_owner == wnd->xwindow) {
		new_owner = 0;
	}
	if (new_owner == wnd->owner) {
		return;
	}
	const auto old_owner = std::exchange(wnd->owner, 0);
	if (old_owner) {
		unwatch_owner(old_owner);
	}
	if (new_owner) {
		if (watch_owner(new_owner)) { wnd->owner = new_owner; }
		else                        { wnd->owner_gone_pending = true; }
	}
	update_owner_hints(wnd);
	if (wnd->owner && wnd->visible) {
		// Window managers don't move a window which is already on the screen until something else happens to its owner.
		// (The owner may have been destroyed by now.)
		const auto trap = error_trap{xdisplay_};
		auto changes = XWindowChanges{};
		changes.sibling    = wnd->owner;
		changes.stack_mode = Above;
		XReconfigureWMWindow(xdisplay_, wnd->xwindow, DefaultScreen(xdisplay_), CWSibling | CWStackMode, &changes);
	}
}

auto set(window* wnd, edwin::position position) -> void {
	if (!wnd->xwindow) { return; }
	wnd->position = position;
	update_size_hints(wnd);
	XMoveWindow(xdisplay_, wnd->xwindow, position.x, position.y);
	XFlush(xdisplay_);
}

auto set(window* wnd, edwin::position position, edwin::size size) -> void {
	if (!wnd->xwindow) { return; }
	wnd->position = position;
	wnd->size     = clamp(size);
	// The hints go first. A window which can't be resized would otherwise be held to its old size.
	update_size_hints(wnd);
	wnd->resize_serial = NextRequest(xdisplay_);
	XMoveResizeWindow(xdisplay_, wnd->xwindow, position.x, position.y, wnd->size.width, wnd->size.height);
	XFlush(xdisplay_);
}

auto set(window* wnd, edwin::resizable resizable) -> void {
	if (!wnd->xwindow) { return; }
	wnd->resizable = resizable;
	update_size_hints(wnd);
	XFlush(xdisplay_);
}

auto set(window* wnd, edwin::size size) -> void {
	if (!wnd->xwindow) { return; }
	wnd->size = clamp(size);
	update_size_hints(wnd);
	wnd->resize_serial = NextRequest(xdisplay_);
	XResizeWindow(xdisplay_, wnd->xwindow, wnd->size.width, wnd->size.height);
	XFlush(xdisplay_);
}

auto set(window* wnd, edwin::title title) -> void {
	if (!wnd->xwindow) { return; }
	const auto text = std::string{title.value};
	XStoreName(xdisplay_, wnd->xwindow, text.c_str());
	// (WM_NAME, above, isn't UTF-8. It's for window managers which don't know about this one.)
	XChangeProperty(xdisplay_, wnd->xwindow, atoms_.net_wm_name, atoms_.utf8_string, 8, PropModeReplace, reinterpret_cast<const unsigned char*>(text.data()), int(text.size()));
	XFlush(xdisplay_);
}

auto set(window* wnd, edwin::visible visible) -> void {
	if (!wnd->xwindow) { return; }
	if (visible.value) {
		if (!wnd->visible) {
			// (The window manager removes this when the window is hidden, so it's needed each time.)
			write_skip_taskbar(wnd);
		}
		XMapWindow(xdisplay_, wnd->xwindow);
		if (!wnd->visible && wnd->owner) {
			// If the window was hidden only just now, the window manager may remove what was written above.
			send_skip_taskbar(wnd);
		}
	}
	else if (wnd->visible) {
		// (Not just XUnmapWindow, which does nothing if the window is minimised. The window manager would still have it.)
		XWithdrawWindow(xdisplay_, wnd->xwindow, DefaultScreen(xdisplay_));
	}
	wnd->visible = visible.value;
	XFlush(xdisplay_);
}

auto set(window* wnd, fn::on_window_closed cb) -> void {
	wnd->on_closed = std::move(cb);
}

auto set(window* wnd, fn::on_window_resized cb) -> void {
	wnd->on_resized = std::move(cb);
}

auto set(window* wnd, fn::on_window_resizing cb) -> void {
	wnd->on_resizing = std::move(cb);
}

auto set(window* wnd, fn::on_scale_changed cb) -> void {
	wnd->on_scale_changed = std::move(cb);
}

auto set(window* wnd, fn::on_owner_gone cb) -> void {
	wnd->on_owner_gone = std::move(cb);
}

static
auto on_configure_notify(const XConfigureEvent& event) -> void {
	const auto wnd = get_window(event.window);
	if (!wnd) {
		return;
	}
	const auto size = edwin::size{event.width, event.height};
	if (size.width == wnd->actual_size.width && size.height == wnd->actual_size.height) {
		return; // It was only moved.
	}
	const auto is_wanted_size = size.width == wnd->size.width && size.height == wnd->size.height;
	if (!is_wanted_size && event.serial < wnd->resize_serial) {
		return; // It's from before the window was last given a size.
	}
	wnd->actual_size = size;
	wnd->size        = size;
	if (is_wanted_size) {
		wnd->user_resized_at.reset();
		call(wnd->on_resized, size);
		return;
	}
	wnd->user_resized_at = std::chrono::steady_clock::now();
	call(wnd->on_resizing, size);
}

// Calls on_resized for windows which the user seems to have finished resizing.
static
auto finish_resizing() -> void {
	const auto now = std::chrono::steady_clock::now();
	for (const auto xwindow : get_xwindows()) {
		if (const auto wnd = get_window(xwindow); wnd && wnd->user_resized_at && now - *wnd->user_resized_at >= RESIZE_SETTLE_TIME) {
			wnd->user_resized_at.reset();
			call(wnd->on_resized, wnd->actual_size);
		}
	}
}

// The X resources may have changed, and the desktop's scale with them. Every window is told if it has.
static
auto on_property_notify(Display* xdisplay, const XPropertyEvent& event) -> void {
	if (event.window != DefaultRootWindow(xdisplay) || event.atom != atoms_.resource_manager) {
		return;
	}
	const auto scale = read_scale(xdisplay);
	if (scale.value == scale_.value) {
		return;
	}
	scale_ = scale;
	for (const auto xwindow : get_xwindows()) {
		if (const auto wnd = get_window(xwindow)) {
			call(wnd->on_scale_changed, scale);
		}
	}
}

static
auto on_client_message(const XClientMessageEvent& event) -> void {
	if (event.message_type != atoms_.wm_protocols || Atom(event.data.l[0]) != atoms_.wm_delete_window) {
		return;
	}
	if (const auto wnd = get_window(event.window)) {
		set(wnd, hide);
		call(wnd->on_closed);
	}
}

static
auto on_destroy_notify(const XDestroyWindowEvent& event) -> void {
	if (const auto wnd = get_window(event.window)) {
		// Something else destroyed one of our windows (destroy() would have taken it off the list.) There's nothing left
		// for the setters to work on, but it's still up to the user to call destroy().
		std::erase_if(window_list_, [wnd](const entry& e) { return e.wnd == wnd; });
		wnd->xwindow = 0;
		wnd->visible = false;
		if (const auto owner = std::exchange(wnd->owner, 0)) {
			unwatch_owner(owner);
		}
		call(wnd->on_closed);
	}
	for (const auto xwindow : get_xwindows()) {
		if (const auto wnd = get_window(xwindow); wnd && wnd->owner == event.window) {
			wnd->owner = 0;
			update_owner_hints(wnd);
			call(wnd->on_owner_gone);
		}
	}
}

static
auto report_missing_owners() -> void {
	for (const auto xwindow : get_xwindows()) {
		if (const auto wnd = get_window(xwindow); wnd && std::exchange(wnd->owner_gone_pending, false)) {
			call(wnd->on_owner_gone);
		}
	}
}

auto process_messages() -> void {
	const auto xdisplay = get_xdisplay();
	if (!xdisplay) {
		// There's no X display (DISPLAY isn't set, or the X server couldn't be reached), so there can't be any windows,
		// and there are no messages for them.
		return;
	}
	report_missing_owners();
	XEvent event;
	while (XPending(xdisplay)) {
		XNextEvent(xdisplay, &event);
		switch (event.type) {
			case ConfigureNotify: { on_configure_notify(event.xconfigure); break; }
			case ClientMessage:   { on_client_message(event.xclient); break; }
			case DestroyNotify:   { on_destroy_notify(event.xdestroywindow); break; }
			case PropertyNotify:  { on_property_notify(xdisplay, event.xproperty); break; }
			default:              { break; }
		}
	}
	finish_resizing();
}

auto app_beg(edwin::fn::frame frame, edwin::frame_interval interval) -> void {
	app_schedule_stop_ = false;
	auto next_frame = std::chrono::steady_clock::now();
	for (;;) {
		process_messages();
		if (frame.fn) {
			frame.fn();
		}
		if (app_schedule_stop_) {
			return;
		}
		// (If it has fallen behind then it carries on from now, rather than rushing to catch up.)
		next_frame = std::max(next_frame + interval.value, std::chrono::steady_clock::now());
		std::this_thread::sleep_until(next_frame);
	}
}

auto app_end() -> void {
	app_schedule_stop_ = true;
}

} // edwin
