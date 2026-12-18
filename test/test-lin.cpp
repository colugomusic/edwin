// Regression tests for edwin on Linux.
//
// Each test is run in a process of its own (see CMakeLists.txt), because edwin opens the X display once, the first
// time it's needed, and keeps it.

#include "edwin.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <X11/Xatom.h>
#include <X11/Xlib.h>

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
auto process_until(auto done) -> bool {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{1};
	while (std::chrono::steady_clock::now() < deadline) {
		edwin::process_messages();
		if (done()) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds{5});
	}
	return false;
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
	// The same scale again, and a value which makes no sense: no change.
	set_x_resources("Xft.dpi:\t144\nXcursor.size:\t32\n");
	check(!process_until([&] { return a_heard.size() > 2; }), "a window isn't told when the resources change but the scale doesn't");
	// Without Xft.dpi (Xft.dpiX isn't it), the scale is 1 again.
	set_x_resources("Xft.dpiX:\t300\nfoo:\t1\n");
	check(process_until([&] { return a_heard.size() == 3; }) && a_heard.back() == 1.0f, "without Xft.dpi, the scale goes back to 1");
	set_x_resources("Xft.dpi:\tlots\n");
	check(!process_until([&] { return a_heard.size() > 3; }), "an Xft.dpi which isn't a number is ignored");
	check(edwin::get_scale(*a).value == 1.0f, "an Xft.dpi which isn't a number means a scale of 1");
	// A window which a callback destroys isn't called afterwards (and nothing breaks.)
	edwin::set(a, edwin::fn::on_scale_changed{[&](edwin::scale s) { a_heard.push_back(s.value); if (b) { edwin::destroy(b); b = nullptr; } }});
	const auto b_before = b_heard.size();
	set_x_resources("Xft.dpi:\t96\nXft.dpi:\t288\n");
	check(process_until([&] { return a_heard.size() == 4; }), "a window is told when the scale changes after a callback destroys another window");
	check(a_heard.back() == 3.0f, "if Xft.dpi is there twice, the last one counts");
	check(b == nullptr && b_heard.size() <= b_before + 1, "the destroyed window isn't called after it's gone");
	edwin::destroy(a);
	if (b) { edwin::destroy(b); }
}

} // namespace

auto main(int argc, const char* argv[]) -> int {
	const auto test = argc > 1 ? std::string_view{argv[1]} : std::string_view{};
	if      (test == "no-display")          { test_no_display(); }
	else if (test == "unreachable-display") { test_unreachable_display(); }
	else if (test == "display-comes-back")  { test_display_comes_back(); }
	else if (test == "scale-at-start")      { test_scale_at_start(); }
	else if (test == "scale-changes")       { test_scale_changes(); }
	else {
		std::fprintf(stderr, "Unknown test '%.*s'\n", int(test.size()), test.data());
		return EXIT_FAILURE;
	}
	return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
