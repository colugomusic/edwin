// Regression tests for edwin on Linux.
//
// Each test is run in a process of its own (see CMakeLists.txt), because edwin opens the X display once, the first
// time it's needed, and keeps it.

#include "edwin-ext.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

namespace {

int failures = 0;

auto check(bool ok, std::string_view what) -> void {
	if (!ok) {
		std::fprintf(stderr, "FAILED: %.*s\n", int(what.size()), what.data());
		failures++;
	}
}

// When there is no X display (DISPLAY isn't set, or the X server can't be reached), edwin can't make windows, but the
// message loop must still work. It used to call XPending() with a null display and crash.
auto run_without_a_display() -> void {
	check(edwin::create({}) == nullptr, "create() without a display returns nullptr");
	edwin::process_messages();
	auto frames = 0;
	edwin::app_beg({[&frames] {
		if (++frames == 3) {
			edwin::app_end();
		}
	}}, {std::chrono::milliseconds{1}});
	check(frames == 3, "app_beg() without a display calls the frame callback until app_end()");
}

auto test_no_display() -> void {
	unsetenv("DISPLAY");
	run_without_a_display();
}

// DISPLAY is set, but there's no X server there (or it refused the connection.)
auto test_unreachable_display() -> void {
	setenv("DISPLAY", ":12345", 1);
	run_without_a_display();
}

// The X server couldn't be reached when edwin first tried, but it can now. Windows can be made from then on.
// (Run with an X server, e.g. under xvfb-run.)
auto test_display_comes_back() -> void {
	const auto display = std::getenv("DISPLAY");
	if (!display) {
		std::fprintf(stderr, "FAILED: this test needs an X server (DISPLAY isn't set)\n");
		failures++;
		return;
	}
	const auto saved = std::string{display};
	unsetenv("DISPLAY");
	check(edwin::create({}) == nullptr, "create() without a display returns nullptr");
	edwin::process_messages();
	setenv("DISPLAY", saved.c_str(), 1);
	// process_messages() doesn't try again, but it mustn't get in the way.
	edwin::process_messages();
	edwin::window_config cfg;
	cfg.size = {100, 100};
	const auto wnd = edwin::create(cfg);
	check(wnd != nullptr, "create() tries to open the display again, and succeeds now that there is one");
	if (wnd) {
		edwin::process_messages();
		edwin::destroy(wnd);
		edwin::process_messages();
	}
}

// The X resources (the root window's RESOURCE_MANAGER property), set the way xrdb sets them, through a connection of
// its own. Nothing means there are none. The connection is kept open: an X server resets (and forgets the resources)
// when its last client disconnects, which it would do if this was the only one.
auto set_x_resources(std::optional<std::string_view> text) -> void {
	static const auto xdisplay = XOpenDisplay(nullptr);
	if (!xdisplay) {
		check(false, "the test can open the X display to set the X resources");
		return;
	}
	const auto root     = DefaultRootWindow(xdisplay);
	const auto property = XInternAtom(xdisplay, "RESOURCE_MANAGER", False);
	if (text) { XChangeProperty(xdisplay, root, property, XA_STRING, 8, PropModeReplace, reinterpret_cast<const unsigned char*>(text->data()), int(text->size())); }
	else      { XDeleteProperty(xdisplay, root, property); }
	XSync(xdisplay, False);
}

// Processes messages until `done`, for up to a second. (Or for the whole second, to see that something doesn't happen.)
auto process_until(auto done, std::chrono::seconds limit = std::chrono::seconds{1}) -> bool {
	const auto deadline = std::chrono::steady_clock::now() + limit;
	while (std::chrono::steady_clock::now() < deadline) {
		edwin::process_messages();
		if (done()) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds{5});
	}
	return false;
}

// The same, for something which should happen. (It's given much longer, because that only makes a difference if it fails.)
auto soon(auto done) -> bool {
	return process_until(done, std::chrono::seconds{10});
}

auto needs_display() -> bool {
	if (!std::getenv("DISPLAY")) {
		std::fprintf(stderr, "FAILED: this test needs an X server (DISPLAY isn't set)\n");
		failures++;
		return false;
	}
	return true;
}

// The desktop's scale is Xft.dpi / 96, if it was set before edwin opened the display. (Run with an X server.)
auto test_scale_at_start() -> void {
	if (!needs_display()) { return; }
	set_x_resources("Xcursor.size:\t24\nXft.dpi:\t192\n");
	edwin::window_config cfg;
	cfg.size = {100, 100};
	const auto wnd = edwin::create(cfg);
	check(wnd != nullptr, "create() makes a window");
	if (!wnd) { return; }
	check(edwin::get_scale(*wnd).value == 2.0f, "the scale is Xft.dpi / 96");
	edwin::destroy(wnd);
}

// When the X resources change, every window is told the desktop's new scale, if it has changed. (Run with an X server.)
auto test_scale_changes() -> void {
	if (!needs_display()) { return; }
	set_x_resources(std::nullopt);
	std::vector<float> a_heard, b_heard;
	edwin::window* b = nullptr;
	edwin::window_config cfg;
	cfg.size = {100, 100};
	cfg.on_scale_changed = {[&a_heard](edwin::scale s) { a_heard.push_back(s.value); }};
	const auto a = edwin::create(cfg);
	cfg.on_scale_changed = {[&b_heard](edwin::scale s) { b_heard.push_back(s.value); }};
	b = edwin::create(cfg);
	check(a && b, "create() makes the windows");
	if (!a || !b) { return; }
	check(edwin::get_scale(*a).value == 1.0f, "without Xft.dpi, the scale is 1");
	set_x_resources("Xcursor.size:\t24\nXft.dpi:\t192\n");
	check(process_until([&] { return a_heard.size() == 1 && b_heard.size() == 1; }), "both windows are told when the scale changes");
	check(a_heard == std::vector<float>{2.0f} && b_heard == std::vector<float>{2.0f}, "they're told the new scale, Xft.dpi / 96");
	check(edwin::get_scale(*a).value == 2.0f, "get_scale() has the new scale");
	set_x_resources("Xft.dpi:  144\n");
	check(process_until([&] { return a_heard.size() == 2; }), "a window is told when the scale changes again");
	check(edwin::get_scale(*a).value == 1.5f, "spaces between the name and the value are allowed");
	// The same scale again: no change.
	set_x_resources("Xft.dpi:\t144\nXcursor.size:\t32\n");
	check(!process_until([&] { return a_heard.size() > 2; }), "a window isn't told when the resources change but the scale doesn't");
	// Without Xft.dpi (Xft.dpiX isn't it), the scale is 1 again.
	set_x_resources("Xft.dpiX:\t300\nfoo:\t1\n");
	check(process_until([&] { return a_heard.size() == 3; }) && a_heard.back() == 1.0f, "without Xft.dpi, the scale goes back to 1");
	set_x_resources("Xft.dpi:\tlots\n");
	check(!process_until([&] { return a_heard.size() > 3; }), "an Xft.dpi which isn't a number is ignored");
	check(edwin::get_scale(*a).value == 1.0f, "an Xft.dpi which isn't a number means a scale of 1");
	// A window which a callback destroys isn't called afterwards (and nothing breaks.)
	auto b_when_destroyed = b_heard.size();
	edwin::set(a, edwin::fn::on_scale_changed{[&](edwin::scale s) { a_heard.push_back(s.value); if (b) { b_when_destroyed = b_heard.size(); edwin::destroy(b); b = nullptr; } }});
	set_x_resources("Xft.dpi:\t96\nXft.dpi:\t288\n");
	check(process_until([&] { return a_heard.size() == 4; }), "a window is told when the scale changes after a callback destroys another window");
	check(a_heard.back() == 3.0f, "if Xft.dpi is there twice, the last one counts");
	check(b == nullptr && b_heard.size() == b_when_destroyed, "the destroyed window isn't called after it's gone");
	edwin::destroy(a);
	if (b) { edwin::destroy(b); }
}

// The test's own connection to the X server. To the server it's a different program from edwin.
auto other_display() -> Display* {
	static const auto xdisplay = [] {
		// (The windows being asked about may be gone.)
		XSetErrorHandler([](Display*, XErrorEvent*) { return 0; });
		return XOpenDisplay(nullptr);
	}();
	return xdisplay;
}

auto other_window() -> Window {
	const auto xdisplay = other_display();
	const auto out = XCreateSimpleWindow(xdisplay, DefaultRootWindow(xdisplay), 0, 0, 100, 100, 0, 0, 0);
	XSync(xdisplay, False);
	return out;
}

auto atom(const char* name) -> Atom {
	return XInternAtom(other_display(), name, False);
}

// A property which is a list of 32-bit values.
auto get_list(Window xwindow, const char* name) -> std::vector<unsigned long> {
	Atom type;
	int format;
	unsigned long count = 0, after = 0;
	unsigned char* data = nullptr;
	std::vector<unsigned long> out;
	if (XGetWindowProperty(other_display(), xwindow, atom(name), 0, 1 << 20, False, AnyPropertyType, &type, &format, &count, &after, &data) == Success && data) {
		if (format == 32) {
			const auto values = reinterpret_cast<const unsigned long*>(data);
			out.assign(values, values + count);
		}
		XFree(data);
	}
	return out;
}

auto get_text(Window xwindow, const char* name) -> std::string {
	Atom type;
	int format;
	unsigned long count = 0, after = 0;
	unsigned char* data = nullptr;
	std::string out;
	if (XGetWindowProperty(other_display(), xwindow, atom(name), 0, 1 << 20, False, AnyPropertyType, &type, &format, &count, &after, &data) == Success && data) {
		out.assign(reinterpret_cast<const char*>(data), count);
		XFree(data);
	}
	return out;
}

auto get_transient_for(Window xwindow) -> Window {
	Window out = 0;
	return XGetTransientForHint(other_display(), xwindow, &out) ? out : 0;
}

auto skips_taskbar(Window xwindow) -> bool {
	const auto state = get_list(xwindow, "_NET_WM_STATE");
	return std::find(state.begin(), state.end(), atom("_NET_WM_STATE_SKIP_TASKBAR")) != state.end();
}

auto exists(Window xwindow) -> bool {
	XWindowAttributes attributes;
	return XGetWindowAttributes(other_display(), xwindow, &attributes) != 0;
}

auto is_showing(Window xwindow) -> bool {
	XWindowAttributes attributes;
	return XGetWindowAttributes(other_display(), xwindow, &attributes) && attributes.map_state == IsViewable;
}

auto get_size(Window xwindow) -> edwin::size {
	XWindowAttributes attributes = {};
	XGetWindowAttributes(other_display(), xwindow, &attributes);
	return {attributes.width, attributes.height};
}

auto get_max_size(Window xwindow) -> edwin::size {
	XSizeHints hints = {};
	long supplied = 0;
	XGetWMNormalHints(other_display(), xwindow, &hints, &supplied);
	return {hints.max_width, hints.max_height};
}

auto same(edwin::size a, edwin::size b) -> bool {
	return a.width == b.width && a.height == b.height;
}

// What a window manager does when the close button is clicked.
auto click_close(Window xwindow) -> void {
	XEvent event = {};
	event.xclient.type         = ClientMessage;
	event.xclient.window       = xwindow;
	event.xclient.message_type = atom("WM_PROTOCOLS");
	event.xclient.format       = 32;
	event.xclient.data.l[0]    = long(atom("WM_DELETE_WINDOW"));
	XSendEvent(other_display(), xwindow, False, NoEventMask, &event);
	XSync(other_display(), False);
}

// Defaults, titles and icons which used to end the process, or read or write out of bounds.
auto test_properties() -> void {
	if (!needs_display()) { return; }
	const auto wnd = edwin::create({});
	check(wnd != nullptr, "a window can be made with everything defaulted");
	if (!wnd) { return; }
	const auto xwindow = edwin::get_xwindow(*wnd);
	check(exists(xwindow), "it exists as soon as create() returns");
	check(same(get_size(xwindow), {10, 10}), "it has the smallest size");
	edwin::set(wnd, edwin::size{-1, 100});
	check(soon([&] { return same(get_size(xwindow), {10, 100}); }), "a negative size is clamped");
	edwin::set(wnd, edwin::title{std::string_view{"Hello"}.substr(0, 2)});
	check(soon([&] { return get_text(xwindow, "WM_NAME") == "He"; }), "a title doesn't have to be terminated");
	edwin::set(wnd, edwin::title{"\xc3\xa9"});
	check(soon([&] { return get_text(xwindow, "_NET_WM_NAME") == "\xc3\xa9"; }), "a title is UTF-8");
	const auto pixels = std::vector<edwin::rgba>(100, edwin::rgba{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}});
	edwin::set(wnd, edwin::icon{{2, 2}, pixels});
	check(soon([&] { return get_list(xwindow, "_NET_WM_ICON") == std::vector<unsigned long>{2, 2, 0x04010203, 0x04010203, 0x04010203, 0x04010203}; }), "extra icon pixels are ignored");
	edwin::set(wnd, edwin::icon{{20, 20}, pixels});
	check(get_list(xwindow, "_NET_WM_ICON").size() == 6, "an icon with too few pixels is ignored");
	edwin::set(wnd, edwin::icon{});
	check(soon([&] { return get_list(xwindow, "_NET_WM_ICON").empty(); }), "an empty icon removes it");
	edwin::destroy(wnd);
	check(soon([&] { return !exists(xwindow); }), "destroy() destroys it straight away");
}

auto test_resize() -> void {
	if (!needs_display()) { return; }
	std::vector<edwin::size> resizing, resized;
	edwin::window_config cfg;
	cfg.size       = {200, 100};
	cfg.resizable  = {true};
	cfg.visible    = edwin::show;
	cfg.on_resizing = {[&](edwin::size size) { resizing.push_back(size); }};
	cfg.on_resized  = {[&](edwin::size size) { resized.push_back(size); }};
	const auto wnd = edwin::create(cfg);
	if (!wnd) { check(false, "create() makes a window"); return; }
	const auto xwindow = edwin::get_xwindow(*wnd);
	edwin::set(wnd, edwin::size{300, 200});
	check(soon([&] { return same(get_size(xwindow), {300, 200}); }) && get_max_size(xwindow).width > 300, "a resizable window can still be resized after its size is set");
	check(process_until([&] { return !resized.empty(); }) && same(resized.back(), {300, 200}), "on_resized is called when the size is set");
	check(resizing.empty(), "on_resizing isn't");
	resized.clear();
	XMoveWindow(other_display(), xwindow, 50, 50);
	XSync(other_display(), False);
	check(!process_until([&] { return !resizing.empty() || !resized.empty(); }), "neither is called when it's only moved");
	// (This stands in for the user resizing it.)
	XResizeWindow(other_display(), xwindow, 400, 300);
	XSync(other_display(), False);
	check(process_until([&] { return !resizing.empty(); }) && same(resizing.back(), {400, 300}) && resized.empty(), "on_resizing is called while it's being resized");
	check(process_until([&] { return !resized.empty(); }) && resized.size() == 1 && same(resized.back(), {400, 300}), "then on_resized, once");
	edwin::set(wnd, edwin::resizable{false});
	check(soon([&] { return same(get_max_size(xwindow), {400, 300}); }), "a window made not resizable is kept at the size it is");
	edwin::destroy(wnd);
}

// Closing a window hides it and calls on_closed. It isn't destroyed until destroy() is called.
auto test_close() -> void {
	if (!needs_display()) { return; }
	auto closed = 0;
	edwin::window_config cfg;
	cfg.size      = {100, 100};
	cfg.visible   = edwin::show;
	cfg.on_closed = {[&] { closed++; }};
	auto wnd = edwin::create(cfg);
	if (!wnd) { check(false, "create() makes a window"); return; }
	auto xwindow = edwin::get_xwindow(*wnd);
	const auto protocols = get_list(xwindow, "WM_PROTOCOLS");
	check(protocols == std::vector<unsigned long>{atom("WM_DELETE_WINDOW")}, "the window manager is told to ask before closing it");
	click_close(xwindow);
	check(process_until([&] { return closed == 1; }), "on_closed is called");
	check(soon([&] { return !is_showing(xwindow); }) && exists(xwindow), "it's hidden, but not destroyed");
	edwin::set(wnd, edwin::show);
	check(soon([&] { return is_showing(xwindow); }), "it can be shown again");
	edwin::set(wnd, edwin::fn::on_window_closed{[&] { closed++; edwin::destroy(wnd); wnd = nullptr; }});
	click_close(xwindow);
	check(soon([&] { return closed == 2 && !exists(xwindow); }), "on_closed can destroy it");
	edwin::process_messages();
	// Something else destroys it.
	wnd = edwin::create(cfg);
	xwindow = edwin::get_xwindow(*wnd);
	XDestroyWindow(other_display(), xwindow);
	XSync(other_display(), False);
	check(process_until([&] { return closed == 3; }), "on_closed is called if something else destroys it");
	edwin::set(wnd, edwin::size{50, 50});
	edwin::set(wnd, edwin::hide);
	edwin::destroy(wnd);
	edwin::process_messages();
}

auto test_owner_hints() -> void {
	if (!needs_display()) { return; }
	const auto owner = other_window();
	edwin::window_config cfg;
	cfg.size  = {100, 100};
	cfg.owner = edwin::make_owner(owner);
	auto wnd = edwin::create(cfg);
	if (!wnd) { check(false, "create() makes a window"); return; }
	auto xwindow = edwin::get_xwindow(*wnd);
	check(get_transient_for(xwindow) == owner, "the owner in the config is set before the window is shown");
	check(skips_taskbar(xwindow), "and so is that it's not for the taskbar");
	edwin::set(wnd, edwin::owner{});
	check(soon([&] { return get_transient_for(xwindow) == 0 && !skips_taskbar(xwindow); }), "it can be made independent");
	edwin::set(wnd, edwin::make_owner(*wnd));
	check(get_transient_for(xwindow) == 0, "it can't own itself");
	edwin::set(wnd, edwin::make_owner(owner));
	check(soon([&] { return get_transient_for(xwindow) == owner && skips_taskbar(xwindow); }), "an owner can be set afterwards");
	edwin::set(wnd, edwin::show);
	check(soon([&] { return is_showing(xwindow); }), "it can be shown");
	edwin::set(wnd, edwin::hide);
	check(soon([&] { return !is_showing(xwindow); }), "it can be hidden");
	edwin::destroy(wnd);
	check(exists(owner), "the owner isn't destroyed with it");
}

auto test_owner_gone() -> void {
	if (!needs_display()) { return; }
	auto gone_a = 0, gone_b = 0;
	auto owner = other_window();
	edwin::window *a = nullptr, *b = nullptr;
	edwin::window_config cfg;
	cfg.size          = {100, 100};
	cfg.visible       = edwin::show;
	cfg.owner         = edwin::make_owner(owner);
	cfg.on_owner_gone = {[&] { gone_a++; }};
	a = edwin::create(cfg);
	cfg.on_owner_gone = {[&] { gone_b++; edwin::destroy(b); }};
	b = edwin::create(cfg);
	const auto xa = edwin::get_xwindow(*a), xb = edwin::get_xwindow(*b);
	XDestroyWindow(other_display(), owner);
	XSync(other_display(), False);
	check(process_until([&] { return gone_a && gone_b; }), "each window is told when the owner is destroyed");
	check(soon([&] { return is_showing(xa) && get_transient_for(xa) == 0; }), "a window whose owner is gone is independent");
	check(soon([&] { return !exists(xb); }), "on_owner_gone can destroy the window");
	check(!process_until([&] { return gone_a > 1 || gone_b > 1; }), "they're only told once");
	// It's already gone when it's set.
	edwin::set(a, edwin::make_owner(owner));
	check(gone_a == 1, "on_owner_gone isn't called from inside set()");
	check(process_until([&] { return gone_a == 2; }), "a window is told if the owner it's given doesn't exist");
	cfg.on_owner_gone = {[&] { gone_b++; }};
	b = edwin::create(cfg);
	check(b && process_until([&] { return gone_b == 2; }), "and so is one which is made with an owner which doesn't exist");
	// The owner is one of edwin's own windows.
	edwin::set(a, edwin::make_owner(*b));
	edwin::destroy(b);
	check(process_until([&] { return gone_a == 3; }) && exists(xa), "a window is told when an owner of the same program is destroyed");
	// A window which has been given another owner doesn't care about the old one.
	owner = other_window();
	const auto owner2 = other_window();
	edwin::set(a, edwin::make_owner(owner));
	edwin::set(a, edwin::make_owner(owner2));
	XDestroyWindow(other_display(), owner);
	XSync(other_display(), False);
	check(!process_until([&] { return gone_a > 3; }), "a window isn't told about an owner it no longer has");
	edwin::destroy(a);
}

auto spawn(std::vector<const char*> args, int out = -1) -> pid_t {
	args.push_back(nullptr);
	const auto pid = fork();
	if (pid == 0) {
		if (out >= 0) { dup2(out, STDOUT_FILENO); }
		execvp(args[0], const_cast<char* const*>(args.data()));
		_exit(127);
	}
	return pid;
}

auto end(pid_t pid) -> void {
	kill(pid, SIGKILL);
	waitpid(pid, nullptr, 0);
}

// Run by the test below, as a separate process: makes a window, prints its handle, and carries on until it's killed.
auto be_an_owner() -> void {
	edwin::window_config cfg;
	cfg.size     = {400, 300};
	cfg.position = {50, 50};
	cfg.title    = {"owner"};
	cfg.visible  = edwin::show;
	const auto wnd = edwin::create(cfg);
	if (!wnd) { return; }
	const auto xwindow = (unsigned long)(edwin::get_xwindow(*wnd));
	if (write(STDOUT_FILENO, &xwindow, sizeof(xwindow)) != sizeof(xwindow)) { return; }
	edwin::app_beg({}, {std::chrono::milliseconds{10}});
}

auto send_to_root(Window xwindow, const char* type, long value) -> void {
	XEvent event = {};
	event.xclient.type         = ClientMessage;
	event.xclient.window       = xwindow;
	event.xclient.message_type = atom(type);
	event.xclient.format       = 32;
	event.xclient.data.l[0]    = value;
	XSendEvent(other_display(), DefaultRootWindow(other_display()), False, SubstructureNotifyMask | SubstructureRedirectMask, &event);
	XSync(other_display(), False);
}

auto activate(Window xwindow) -> void {
	send_to_root(xwindow, "_NET_ACTIVE_WINDOW", 2);
}

auto is_above(Window upper, Window lower) -> bool {
	const auto stack = get_list(DefaultRootWindow(other_display()), "_NET_CLIENT_LIST_STACKING");
	const auto u = std::find(stack.begin(), stack.end(), upper);
	const auto l = std::find(stack.begin(), stack.end(), lower);
	return u != stack.end() && l != stack.end() && u > l;
}

// The whole thing, with a real window manager: two windows which belong to a window of another process, and a window of
// another application.
auto test_owner_wm(const char* wm) -> void {
	if (!needs_display()) { return; }
	const auto wm_pid = spawn({wm});
	const auto root = DefaultRootWindow(other_display());
	if (!soon([&] { return !get_list(root, "_NET_SUPPORTING_WM_CHECK").empty(); })) {
		check(false, "the window manager starts");
		end(wm_pid);
		return;
	}
	auto fds = std::array<int, 2>{};
	if (pipe(fds.data()) != 0) { check(false, "a pipe can be made"); return; }
	const auto owner_pid = spawn({"/proc/self/exe", "be-an-owner"}, fds[1]);
	auto a = Window{0};
	check(read(fds[0], &a, sizeof(a)) == sizeof(a), "the other process makes the owner");
	auto gone = 0;
	edwin::window_config cfg;
	cfg.size          = {200, 150};
	cfg.position      = {100, 100};
	cfg.visible       = edwin::show;
	cfg.owner         = edwin::make_owner(a);
	cfg.on_owner_gone = {[&] { gone++; }};
	const auto wb = edwin::create(cfg);
	const auto wc = edwin::create(cfg);
	const auto b = edwin::get_xwindow(*wb), c = edwin::get_xwindow(*wc);
	const auto x = other_window();
	XMapWindow(other_display(), x);
	XSync(other_display(), False);
	const auto all_showing = [&] {
		// (Openbox doesn't get round to events which came while it was starting until there's another one. This one is harmless.)
		send_to_root(x, "_NET_REQUEST_FRAME_EXTENTS", 0);
		return is_showing(a) && is_showing(b) && is_showing(c) && is_showing(x);
	};
	check(soon(all_showing), "all the windows are shown");
	check(soon([&] { return is_above(b, a) && is_above(c, a); }), "the windows are above their owner");
	check(soon([&] { return skips_taskbar(b) && skips_taskbar(c); }), "they have no taskbar buttons");
	activate(x);
	check(soon([&] { return is_above(x, b) && is_above(x, c) && is_above(x, a); }), "another application's window can be above them");
	activate(a);
	check(soon([&] { return is_above(a, x); }), "the owner comes to the front");
	check(soon([&] { return is_above(b, a) && is_above(c, a); }), "and they come with it");
	XIconifyWindow(other_display(), a, DefaultScreen(other_display()));
	XSync(other_display(), False);
	check(soon([&] { return !is_showing(a) && !is_showing(b) && !is_showing(c); }), "they're hidden when the owner is minimised");
	activate(a);
	check(soon([&] { return is_showing(a) && is_showing(b) && is_showing(c); }), "they come back when it's restored");
	check(soon([&] { return is_above(b, a) && is_above(c, a); }), "above it");
	edwin::set(wb, edwin::hide);
	edwin::set(wb, edwin::show);
	check(soon([&] { return is_showing(b) && is_above(b, a) && skips_taskbar(b); }), "a window which is hidden and shown again is still owned");
	edwin::set(wb, edwin::owner{});
	check(soon([&] { return !skips_taskbar(b); }), "a window made independent gets its taskbar button back");
	activate(a);
	check(soon([&] { return is_above(a, b) && is_above(c, a); }), "and the owner can be above it");
	edwin::set(wb, edwin::make_owner(a));
	check(soon([&] { return is_above(b, a); }), "a visible window goes above its owner when it's given one");
	// (Not checked with the window above, because xfwm4 doesn't hide a taskbar button a second time.)
	cfg.owner = {};
	const auto wd = edwin::create(cfg);
	const auto d = edwin::get_xwindow(*wd);
	check(soon([&] { return is_showing(d); }) && !skips_taskbar(d), "a window with no owner has a taskbar button");
	edwin::set(wd, edwin::make_owner(a));
	check(soon([&] { return skips_taskbar(d) && is_above(d, a); }), "it loses it when it's given an owner while it's visible");
	edwin::destroy(wd);
	end(owner_pid);
	check(soon([&] { return gone == 2; }), "they're told when the owner's process is killed");
	check(is_showing(b) && is_showing(c), "and they're still there");
	edwin::destroy(wb);
	edwin::destroy(wc);
	end(wm_pid);
}

} // namespace

auto main(int argc, const char* argv[]) -> int {
	const auto test = argc > 1 ? std::string_view{argv[1]} : std::string_view{};
	if      (test == "no-display")          { test_no_display(); }
	else if (test == "unreachable-display") { test_unreachable_display(); }
	else if (test == "display-comes-back")  { test_display_comes_back(); }
	else if (test == "scale-at-start")      { test_scale_at_start(); }
	else if (test == "scale-changes")       { test_scale_changes(); }
	else if (test == "properties")          { test_properties(); }
	else if (test == "resize")              { test_resize(); }
	else if (test == "close")               { test_close(); }
	else if (test == "owner-hints")         { test_owner_hints(); }
	else if (test == "owner-gone")          { test_owner_gone(); }
	else if (test == "owner-wm" && argc > 2) { test_owner_wm(argv[2]); }
	else if (test == "be-an-owner")         { be_an_owner(); }
	else {
		std::fprintf(stderr, "Unknown test '%.*s'\n", int(test.size()), test.data());
		return EXIT_FAILURE;
	}
	return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
