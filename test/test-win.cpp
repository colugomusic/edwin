// Tests for edwin on Windows.
//
// Each test is run in a process of its own (see CMakeLists.txt), because the process's DPI awareness can only be set
// once.

#include "edwin-ext.hpp"
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <vector>

namespace {

int failures = 0;

auto check(bool ok, std::string_view what) -> void {
	if (!ok) {
		std::fprintf(stderr, "FAILED: %.*s\n", int(what.size()), what.data());
		failures++;
	}
}

auto make_window(edwin::window_config cfg = {}) -> edwin::window* {
	cfg.size = {200, 100};
	const auto wnd = edwin::create(cfg);
	check(wnd != nullptr, "create() makes a window");
	return wnd;
}

// A process which isn't DPI-aware is scaled by Windows, so its windows' scale is always 1.
auto test_scale_unaware() -> void {
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
	const auto wnd = make_window();
	if (!wnd) { return; }
	check(edwin::get_scale(*wnd).value == 1.0f, "the scale is 1 in a process which isn't DPI-aware");
	edwin::destroy(wnd);
}

// In a per-monitor DPI-aware process, the scale is the DPI of the window's monitor / 96.
auto test_scale_aware() -> void {
	check(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE, "the process can be made per-monitor DPI-aware");
	const auto wnd = make_window();
	if (!wnd) { return; }
	const auto expected = float(GetDpiForWindow(edwin::get_hwnd(*wnd))) / 96.0f;
	check(edwin::get_scale(*wnd).value == expected, "the scale is the DPI of the window's monitor / 96");
	edwin::destroy(wnd);
}

// When the window moves to a monitor with a different DPI, it's told the new scale, and then given the size which
// Windows suggests for it there. (The message is sent here as Windows would send it.)
auto test_dpi_changed() -> void {
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	std::vector<float> heard;
	RECT rect_when_told = {};
	edwin::window* wnd = nullptr;
	edwin::window_config cfg;
	cfg.on_scale_changed = {[&](edwin::scale s) {
		heard.push_back(s.value);
		GetWindowRect(edwin::get_hwnd(*wnd), &rect_when_told);
	}};
	wnd = make_window(cfg);
	if (!wnd) { return; }
	const auto hwnd = edwin::get_hwnd(*wnd);
	RECT before = {};
	GetWindowRect(hwnd, &before);
	auto suggested = RECT{before.left + 10, before.top + 20, before.left + 10 + 400, before.top + 20 + 300};
	SendMessage(hwnd, WM_DPICHANGED, MAKEWPARAM(192, 192), reinterpret_cast<LPARAM>(&suggested));
	check(heard == std::vector<float>{2.0f}, "the window is told the new scale (the new DPI / 96)");
	check(EqualRect(&rect_when_told, &before) != FALSE, "it's told before it's resized");
	RECT after = {};
	GetWindowRect(hwnd, &after);
	check(EqualRect(&after, &suggested) != FALSE, "then it's given the size and position which Windows suggests");
	// A callback which destroys the window.
	edwin::set(wnd, edwin::fn::on_scale_changed{[&](edwin::scale s) { heard.push_back(s.value); edwin::destroy(wnd); }});
	suggested = RECT{0, 0, 100, 100};
	SendMessage(hwnd, WM_DPICHANGED, MAKEWPARAM(144, 144), reinterpret_cast<LPARAM>(&suggested));
	check(heard.size() == 2 && heard.back() == 1.5f, "the window is told the new scale again");
	check(IsWindow(hwnd) == FALSE, "a callback can destroy the window");
	edwin::process_messages();
}

} // namespace

auto main(int argc, const char* argv[]) -> int {
	const auto test = argc > 1 ? std::string_view{argv[1]} : std::string_view{};
	if      (test == "scale-unaware") { test_scale_unaware(); }
	else if (test == "scale-aware")   { test_scale_aware(); }
	else if (test == "dpi-changed")   { test_dpi_changed(); }
	else {
		std::fprintf(stderr, "Unknown test '%.*s'\n", int(test.size()), test.data());
		return EXIT_FAILURE;
	}
	return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
