// Regression tests for edwin on Linux.
//
// Each test is run in a process of its own (see CMakeLists.txt), because edwin opens the X display once, the first
// time it's needed, and keeps it.

#include "edwin.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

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

} // namespace

auto main(int argc, const char* argv[]) -> int {
	const auto test = argc > 1 ? std::string_view{argv[1]} : std::string_view{};
	if      (test == "no-display")          { test_no_display(); }
	else if (test == "unreachable-display") { test_unreachable_display(); }
	else if (test == "display-comes-back")  { test_display_comes_back(); }
	else {
		std::fprintf(stderr, "Unknown test '%.*s'\n", int(test.size()), test.data());
		return EXIT_FAILURE;
	}
	return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
