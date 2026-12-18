#include "edwin.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

namespace edwin {

static constexpr auto MIN_SIZE = 10;
static constexpr auto MAX_SIZE = 10000;

struct window {
	Window xwindow = 0;
	edwin::resizable resizable;
	edwin::size size;
	fn::on_window_closed on_closed;
	fn::on_window_resized on_resized;
	fn::on_window_resizing on_resizing;
	fn::on_scale_changed on_scale_changed;
};

struct entry {
	Window xwindow;
	window* wnd;
};

static std::vector<entry> window_list_;
static fn::frame app_frame_;
static bool app_schedule_stop_ = false;

// The connection to the X server. It's opened the first time it's needed. If that fails (DISPLAY isn't set, or the
// server can't be reached) then it's tried again the next time a window is created, but not in process_messages(),
// which is called far too often for that. (Like the rest of edwin, this is only used from one thread.)
static Display* xdisplay_ = nullptr;
static bool xdisplay_tried_ = false;

// The desktop's scale (see get_scale), as it was when it was last looked at.
static edwin::scale scale_;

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
	const auto property = XInternAtom(xdisplay, "RESOURCE_MANAGER", False);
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

auto create(window_config cfg) -> window* {
	auto wnd = std::make_unique<window>();
	const auto xdisplay = open_xdisplay();
	if (!xdisplay) {
		return nullptr;
	}
	const auto screen = DefaultScreen(xdisplay);
	const auto parent = cfg.parent.value ? (Window)(cfg.parent.value) : RootWindow(xdisplay, screen);
	const auto visual = DefaultVisual(xdisplay, screen);
	const auto depth = DefaultDepth(xdisplay, screen);
	const auto border_width = 0;
	wnd->xwindow = XCreateSimpleWindow(xdisplay, parent, cfg.position.x, cfg.position.y, cfg.size.width, cfg.size.height, border_width, BlackPixel(xdisplay, screen), WhitePixel(xdisplay, screen));
	if (!wnd->xwindow) {
		return nullptr;
	}
	wnd->size = cfg.size;
	window_list_.push_back({wnd->xwindow, wnd.get()});
	set(wnd.get(), cfg.on_closed);
	set(wnd.get(), cfg.on_resized);
	set(wnd.get(), cfg.on_resizing);
	set(wnd.get(), cfg.on_scale_changed);
	set(wnd.get(), cfg.icon);
	set(wnd.get(), cfg.resizable);
	set(wnd.get(), cfg.title);
	set(wnd.get(), cfg.visible);
	return wnd.release();
}

auto destroy(window* wnd) -> void {
	if (!wnd) { return; }
	if (!wnd->xwindow) { return; }
	const auto xdisplay = get_xdisplay();
	if (!xdisplay) { return; }
	auto match = [wnd](const entry& e) { return e.wnd == wnd; };
	window_list_.erase(std::remove_if(window_list_.begin(), window_list_.end(), match), window_list_.end());
	XDestroyWindow(xdisplay, wnd->xwindow);
	delete wnd;
}

auto get_native_handle(const window& w) -> native_handle {
	return native_handle{(void*)(w.xwindow)};
}

auto get_xwindow(const window& w) -> Window {
	return w.xwindow;
}

auto get_scale(const window& w) -> scale {
	return scale_;
}

auto set(window* wnd, edwin::icon icon) -> void {
	// I don't know if this code works because my window
	// manager doesn't actually have window icons.
	if (icon.size.width <= 0 || icon.size.height <= 0) {
		return;
	}
	std::vector<unsigned long> icon_data;
	icon_data.resize(2 + (icon.size.width * icon.size.height));
	icon_data[0] = icon.size.width;
	icon_data[1] = icon.size.height;
	for (size_t i = 0; i < icon.pixels.size(); ++i) {
		long unsigned int value = 0;
		value |= (long unsigned int)(icon.pixels[i].a); value <<= 8;
		value |= (long unsigned int)(icon.pixels[i].r); value <<= 8;
		value |= (long unsigned int)(icon.pixels[i].g); value <<= 8;
		value |= (long unsigned int)(icon.pixels[i].b);
		icon_data[i + 2] = value;
	}
	const auto xdisplay = get_xdisplay();
	const auto property = XInternAtom(xdisplay, "_NET_WM_ICON", False);
	XChangeProperty(xdisplay, wnd->xwindow, property, XA_CARDINAL, 32, PropModeReplace, reinterpret_cast<const unsigned char*>(icon_data.data()), icon_data.size());
}

auto set(window* wnd, edwin::position position) -> void {
	XMoveWindow(get_xdisplay(), wnd->xwindow, position.x, position.y);
}

auto set(window* wnd, edwin::position position, edwin::size size) -> void {
	wnd->size = size;
	XMoveResizeWindow(get_xdisplay(), wnd->xwindow, position.x, position.y, size.width, size.height);
	set(wnd, wnd->resizable);
}

auto set(window* wnd, edwin::resizable resizable) -> void {
	XSizeHints hints = {0};
	hints.flags = PMinSize | PMaxSize;
	if (resizable.value) {
		hints.min_width  = MIN_SIZE;
		hints.min_height = MIN_SIZE;
		hints.max_width  = MAX_SIZE;
		hints.max_height = MAX_SIZE;
	}
	else {
		hints.min_width = hints.max_width = wnd->size.width;
		hints.min_height = hints.max_height = wnd->size.height;
	}
	XSetWMNormalHints(get_xdisplay(), wnd->xwindow, &hints);
}

auto set(window* wnd, edwin::size size) -> void {
	wnd->size = size;
	XResizeWindow(get_xdisplay(), wnd->xwindow, size.width, size.height);
	set(wnd, wnd->resizable);
}

auto set(window* wnd, edwin::title title) -> void {
	XStoreName(get_xdisplay(), wnd->xwindow, title.value.data());
}

auto set(window* wnd, edwin::visible visible) -> void {
	if (visible.value) { XMapWindow(get_xdisplay(), wnd->xwindow); }
	else               { XUnmapWindow(get_xdisplay(), wnd->xwindow); }
}

auto set(window* wnd, fn::on_window_closed cb) -> void {
	wnd->on_closed = cb;
}

auto set(window* wnd, fn::on_window_resized cb) -> void {
	wnd->on_resized = cb;
}

auto set(window* wnd, fn::on_window_resizing cb) -> void {
	wnd->on_resizing = cb;
}

auto set(window* wnd, fn::on_scale_changed cb) -> void {
	wnd->on_scale_changed = cb;
}

static
auto on_notify_configure(const XConfigureEvent& event) -> void {
	if (const auto wnd = get_window(event.window)) {
		if (wnd->on_resizing.fn) {
			wnd->on_resizing.fn(size{event.width, event.height});
		}
	}
}

// The X resources may have changed, and the desktop's scale with them. Every window is told if it has.
static
auto on_property_notify(Display* xdisplay, const XPropertyEvent& event) -> void {
	if (event.window != DefaultRootWindow(xdisplay) || event.atom != XInternAtom(xdisplay, "RESOURCE_MANAGER", False)) {
		return;
	}
	const auto scale = read_scale(xdisplay);
	if (scale.value == scale_.value) {
		return;
	}
	scale_ = scale;
	// A callback may destroy windows (its own or others), so each one is looked for again before it's called.
	std::vector<Window> xwindows;
	for (const auto& e : window_list_) {
		xwindows.push_back(e.xwindow);
	}
	for (const auto xwindow : xwindows) {
		if (const auto wnd = get_window(xwindow); wnd && wnd->on_scale_changed.fn) {
			const auto callback = wnd->on_scale_changed;
			callback.fn(scale);
		}
	}
}

static
auto on_client_message(const XEvent& event) -> void {
	if (const auto wnd = get_window(event.xany.window)) {
		if (wnd->on_closed.fn) {
			wnd->on_closed.fn();
		}
		destroy(wnd);
	}
}

auto process_messages() -> void {
	const auto xdisplay = get_xdisplay();
	if (!xdisplay) {
		// There's no X display (DISPLAY isn't set, or the X server couldn't be reached), so there can't be any windows,
		// and there are no messages for them.
		return;
	}
	XEvent event;
	while (XPending(xdisplay)) {
		XNextEvent(xdisplay, &event);
		switch (event.type) {
			case ConfigureNotify: { on_notify_configure(event.xconfigure); break; }
			case DestroyNotify:   { on_client_message(event); break; }
			case PropertyNotify:  { on_property_notify(xdisplay, event.xproperty); break; }
			default:              { break; }
		}
	}
}

auto app_beg(edwin::fn::frame frame, edwin::frame_interval interval) -> void {
	app_frame_ = frame;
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
		next_frame += interval.value;
		std::this_thread::sleep_until(next_frame);
	}
}

auto app_end() -> void {
	app_schedule_stop_ = true;
}

} // edwin
