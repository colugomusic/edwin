// Tests for edwin on Windows.
//
// Each test is run in a process of its own (see CMakeLists.txt), because the process's DPI awareness can only be set
// once.

#include "edwin-ext.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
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

auto style(edwin::window* wnd) -> LONG_PTR {
	return GetWindowLongPtrW(edwin::get_hwnd(*wnd), GWL_STYLE);
}

auto client_size(edwin::window* wnd) -> SIZE {
	RECT r = {};
	GetClientRect(edwin::get_hwnd(*wnd), &r);
	return {r.right - r.left, r.bottom - r.top};
}

// A window which can be resized has a sizing border and a maximize button; one which can't has neither. Changing it
// keeps the client area the same size.
auto test_resizable() -> void {
	edwin::window_config cfg;
	cfg.resizable = {true};
	const auto made_resizable = make_window(cfg);
	if (!made_resizable) { return; }
	check((style(made_resizable) & WS_SIZEBOX) && (style(made_resizable) & WS_MAXIMIZEBOX), "a window made resizable has a sizing border and a maximize button");
	edwin::destroy(made_resizable);
	const auto wnd = make_window();
	if (!wnd) { return; }
	check(!(style(wnd) & WS_SIZEBOX) && !(style(wnd) & WS_MAXIMIZEBOX), "a window made not resizable has neither");
	const auto before = client_size(wnd);
	check(before.cx == 200 && before.cy == 100, "the client area is the size it was made");
	edwin::set(wnd, edwin::resizable{true});
	check((style(wnd) & WS_SIZEBOX) && (style(wnd) & WS_MAXIMIZEBOX), "making it resizable gives it a sizing border and a maximize button");
	auto after = client_size(wnd);
	check(after.cx == 200 && after.cy == 100, "making it resizable doesn't change the size of its client area");
	edwin::set(wnd, edwin::resizable{false});
	check(!(style(wnd) & WS_SIZEBOX) && !(style(wnd) & WS_MAXIMIZEBOX), "making it not resizable takes them away again");
	after = client_size(wnd);
	check(after.cx == 200 && after.cy == 100, "making it not resizable doesn't change the size of its client area");
	// A maximized window which is made not resizable is restored.
	edwin::set(wnd, edwin::resizable{true});
	edwin::set(wnd, edwin::visible{true});
	ShowWindow(edwin::get_hwnd(*wnd), SW_MAXIMIZE);
	check(IsZoomed(edwin::get_hwnd(*wnd)) != FALSE, "the window can be maximized");
	edwin::set(wnd, edwin::resizable{false});
	check(IsZoomed(edwin::get_hwnd(*wnd)) == FALSE, "a maximized window made not resizable is restored");
	after = client_size(wnd);
	check(after.cx == 200 && after.cy == 100, "to the size it was");
	edwin::destroy(wnd);
	edwin::process_messages();
}

// Processes messages until `done`, for up to `limit`.
auto process_until(auto done, std::chrono::milliseconds limit = std::chrono::seconds{10}) -> bool {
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

// Long enough for edwin to notice anything that it's going to.
auto wait_a_while() -> void {
	process_until([] { return false; }, std::chrono::milliseconds{600});
}

auto is_showing(HWND hwnd) -> bool {
	return IsWindowVisible(hwnd) != FALSE;
}

// Is a window above another one?
auto is_above(HWND upper, HWND lower) -> bool {
	for (auto hwnd = GetWindow(lower, GW_HWNDPREV); hwnd; hwnd = GetWindow(hwnd, GW_HWNDPREV)) {
		if (hwnd == upper) {
			return true;
		}
	}
	return false;
}

auto test_properties() -> void {
	const auto wnd = edwin::create({});
	check(wnd != nullptr, "a window can be made with everything defaulted");
	if (!wnd) { return; }
	const auto hwnd = edwin::get_hwnd(*wnd);
	auto text = std::wstring(100, L'\0');
	edwin::set(wnd, edwin::title{std::string_view{"Hello"}.substr(0, 2)});
	text.resize(GetWindowTextW(hwnd, text.data(), 100));
	check(text == L"He", "a title doesn't have to be terminated");
	edwin::set(wnd, edwin::title{"\xc3\xa9"});
	text.resize(100);
	text.resize(GetWindowTextW(hwnd, text.data(), 100));
	check(text == L"\u00e9", "a title is UTF-8");
	const auto pixels = std::vector<edwin::rgba>(100);
	edwin::set(wnd, edwin::icon{{10, 10}, pixels});
	const auto icon = SendMessageW(hwnd, WM_GETICON, ICON_BIG, 0);
	check(icon != 0, "an icon can be set");
	edwin::set(wnd, edwin::icon{{20, 20}, pixels});
	check(SendMessageW(hwnd, WM_GETICON, ICON_BIG, 0) == icon, "an icon with too few pixels is ignored");
	edwin::set(wnd, edwin::icon{});
	check(SendMessageW(hwnd, WM_GETICON, ICON_BIG, 0) == 0, "an empty icon removes it");
	// The size which the window is about to be, while the user is resizing it.
	auto heard = edwin::size{};
	edwin::set(wnd, edwin::size{300, 100});
	edwin::set(wnd, edwin::fn::on_window_resizing{[&](edwin::size size) { heard = size; }});
	auto rect = RECT{};
	GetWindowRect(hwnd, &rect);
	rect.right += 50;
	SendMessageW(hwnd, WM_SIZING, WMSZ_RIGHT, reinterpret_cast<LPARAM>(&rect));
	check(heard.width == 350 && heard.height == 100, "on_resizing is given the new size of the client area");
	auto resized = 0;
	edwin::set(wnd, edwin::fn::on_window_resized{[&](edwin::size) { resized++; }});
	SendMessageW(hwnd, WM_ENTERSIZEMOVE, 0, 0);
	SendMessageW(hwnd, WM_EXITSIZEMOVE, 0, 0);
	SendMessageW(hwnd, WM_SIZE, SIZE_MINIMIZED, 0);
	check(resized == 0, "on_resized isn't called when the window is moved or minimised");
	edwin::destroy(wnd);
}

// Closing a window hides it and calls on_closed. It isn't destroyed until destroy() is called.
auto test_close() -> void {
	auto closed = 0;
	edwin::window_config cfg;
	cfg.visible   = edwin::show;
	cfg.on_closed = {[&] { closed++; }};
	auto wnd = make_window(cfg);
	if (!wnd) { return; }
	auto hwnd = edwin::get_hwnd(*wnd);
	SendMessageW(hwnd, WM_CLOSE, 0, 0);
	check(closed == 1 && IsWindow(hwnd) && !is_showing(hwnd), "closing it hides it, but doesn't destroy it");
	edwin::set(wnd, edwin::show);
	check(is_showing(hwnd), "it can be shown again");
	edwin::set(wnd, edwin::fn::on_window_closed{[&] { closed++; edwin::destroy(wnd); }});
	SendMessageW(hwnd, WM_CLOSE, 0, 0);
	check(closed == 2 && !IsWindow(hwnd), "on_closed can destroy it");
	// Something else destroys it.
	wnd  = make_window(cfg);
	hwnd = edwin::get_hwnd(*wnd);
	DestroyWindow(hwnd);
	check(edwin::get_hwnd(*wnd) == nullptr, "a window which something else destroyed has no handle");
	edwin::set(wnd, edwin::size{50, 50});
	edwin::set(wnd, edwin::show);
	edwin::destroy(wnd);
}

// An owner on the same thread is an ordinary native one, except that its windows outlive it.
auto test_owner_same_thread() -> void {
	auto gone = 0;
	edwin::window_config cfg;
	cfg.visible = edwin::show;
	const auto a = make_window(cfg);
	cfg.owner         = edwin::make_owner(*a);
	cfg.on_owner_gone = {[&] { gone++; }};
	const auto b = make_window(cfg);
	const auto ha = edwin::get_hwnd(*a), hb = edwin::get_hwnd(*b);
	check(GetWindow(hb, GW_OWNER) == ha, "it's the native owner");
	edwin::set(a, edwin::make_owner(*b));
	check(GetWindow(ha, GW_OWNER) == nullptr, "two windows can't own each other");
	SetWindowPos(ha, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
	check(process_until([&] { return is_above(hb, ha); }), "it's above its owner");
	ShowWindow(ha, SW_MINIMIZE);
	check(process_until([&] { return !is_showing(hb); }), "it's hidden when its owner is minimised");
	edwin::set(b, edwin::show);
	check(!is_showing(hb), "showing it has no effect until its owner is restored");
	ShowWindow(ha, SW_RESTORE);
	check(process_until([&] { return is_showing(hb); }), "it's shown when its owner is restored");
	edwin::destroy(a);
	check(IsWindow(hb) && gone == 0, "it isn't destroyed with its owner");
	check(process_until([&] { return gone == 1; }), "it's told that its owner is gone");
	check(GetWindow(hb, GW_OWNER) == nullptr && is_showing(hb), "it's independent now");
	edwin::destroy(b);
}

// ANOTHER PROCESS /////////////////////////////////////////////////////////////////////////////////////////////////////

// The mode in which this program is started again by the tests below: it makes a window, writes its
// handle to its standard output, and carries on until it's killed.
// `owner` is what the window belongs to, if anything. The process hangs when the event is set.
auto be_another_process(HWND owner, HANDLE hang) -> void {
	edwin::window_config cfg;
	cfg.owner   = edwin::make_owner(owner);
	cfg.size    = {300, 200};
	cfg.visible = edwin::show;
	const auto hwnd = edwin::get_hwnd(*edwin::create(cfg));
	auto written = DWORD{0};
	WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), &hwnd, sizeof(hwnd), &written, nullptr);
	for (;;) {
		edwin::process_messages();
		if (WaitForSingleObject(hang, 5) == WAIT_OBJECT_0) {
			Sleep(INFINITE);
		}
	}
}

struct other_process {
	HANDLE process = nullptr;
	HANDLE hang    = nullptr;
	HWND hwnd      = nullptr;
	other_process(HWND owner = nullptr) {
		auto inheritable = SECURITY_ATTRIBUTES{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
		HANDLE read_end = nullptr, write_end = nullptr;
		hang = CreateEventW(&inheritable, TRUE, FALSE, nullptr);
		CreatePipe(&read_end, &write_end, &inheritable, 0);
		auto path = std::wstring(32768, L'\0');
		path.resize(GetModuleFileNameW(nullptr, path.data(), DWORD(path.size())));
		const auto number = [](void* handle) { return std::to_wstring(reinterpret_cast<ULONG_PTR>(handle)); };
		auto command_line = L"\"" + path + L"\" be-another-process " + number(owner) + L" " + number(hang);
		auto startup = STARTUPINFOW{};
		startup.cb         = sizeof(startup);
		startup.dwFlags    = STARTF_USESTDHANDLES;
		startup.hStdOutput = write_end;
		startup.hStdError  = GetStdHandle(STD_ERROR_HANDLE);
		auto info = PROCESS_INFORMATION{};
		if (CreateProcessW(path.c_str(), command_line.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &info)) {
			process = info.hProcess;
			CloseHandle(info.hThread);
			CloseHandle(write_end);
			auto count = DWORD{0};
			ReadFile(read_end, &hwnd, sizeof(hwnd), &count, nullptr);
		}
		CloseHandle(read_end);
		check(hwnd != nullptr, "the other process makes its window");
	}
	~other_process() {
		end();
		CloseHandle(hang);
	}
	auto end() -> void {
		if (process) {
			TerminateProcess(process, 0);
			WaitForSingleObject(process, INFINITE);
			CloseHandle(process);
			process = nullptr;
		}
	}
	auto make_it_hang() -> void {
		SetEvent(hang);
		Sleep(100);
	}
};

auto test_owner_process() -> void {
	auto other = other_process{};
	auto gone = 0;
	edwin::window_config cfg;
	cfg.visible       = edwin::show;
	cfg.owner         = edwin::make_owner(other.hwnd);
	cfg.on_owner_gone = {[&] { gone++; }};
	const auto a = other.hwnd;
	const auto wb = make_window(cfg);
	const auto wc = make_window(cfg);
	const auto b = edwin::get_hwnd(*wb), c = edwin::get_hwnd(*wc);
	const auto native_owner = GetWindow(b, GW_OWNER);
	check(native_owner && GetWindowThreadProcessId(native_owner, nullptr) == GetCurrentThreadId() && !is_showing(native_owner), "the native owner is only a hidden window of this thread's (so there's no taskbar button)");
	check(!(style(wb) & WS_MINIMIZEBOX), "there's no minimise button");
	check(is_above(b, a) && is_above(c, a), "the windows are above their owner straight away");
	const auto b_was_above_c = is_above(b, c);
	const auto flags = UINT{SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE};
	SetWindowPos(a, HWND_TOP, 0, 0, 0, 0, flags);
	check(process_until([&] { return is_above(b, a) && is_above(c, a); }), "they're put above it again when it's raised");
	check(is_above(b, c) == b_was_above_c, "in the same order");
	// Another application's window can cover them, and the owner's own dialogs stay above them.
	const auto x = CreateWindowExW(0, L"STATIC", L"", WS_POPUP | WS_VISIBLE, 0, 0, 50, 50, nullptr, nullptr, nullptr, nullptr);
	SetWindowPos(x, HWND_TOP, 0, 0, 0, 0, flags);
	wait_a_while();
	check(is_above(x, b) && is_above(x, c), "another window can be above them");
	SetWindowPos(a, x, 0, 0, 0, 0, flags);
	SetWindowPos(b, a, 0, 0, 0, 0, flags);
	check(process_until([&] { return is_above(b, a); }), "one which is put below its owner is put back");
	check(is_above(x, b), "but not above what's above its owner");
	SetWindowPos(a, HWND_TOPMOST, 0, 0, 0, 0, flags);
	check(process_until([&] { return is_above(b, a) && is_above(c, a); }), "they're above a topmost owner");
	SetWindowPos(a, HWND_NOTOPMOST, 0, 0, 0, 0, flags);
	check(process_until([&] { return !(GetWindowLongPtrW(b, GWL_EXSTYLE) & WS_EX_TOPMOST) && is_above(b, a) && is_above(c, a); }), "and not topmost once it isn't");
	ShowWindow(a, SW_MINIMIZE);
	check(process_until([&] { return !is_showing(b) && !is_showing(c); }), "they're hidden when it's minimised");
	edwin::set(wb, edwin::hide);
	edwin::set(wc, edwin::show);
	check(!is_showing(c), "showing one has no effect until it's restored");
	ShowWindow(a, SW_RESTORE);
	check(process_until([&] { return is_showing(c); }) && !is_showing(b), "it's shown when it's restored, but one which was hidden isn't");
	edwin::set(wb, edwin::show);
	edwin::set(wb, edwin::owner{});
	check(GetWindow(b, GW_OWNER) == nullptr && is_showing(b) && (style(wb) & WS_MINIMIZEBOX), "a window can be made independent");
	SetWindowPos(a, HWND_TOP, 0, 0, 0, 0, flags);
	wait_a_while();
	check(is_above(a, b) && is_above(c, a), "and then its old owner can be above it");
	edwin::set(wb, edwin::make_owner(a));
	other.end();
	check(process_until([&] { return gone == 2; }), "they're told when the owner's process is killed");
	check(is_showing(b) && is_showing(c) && GetWindow(b, GW_OWNER) == nullptr, "and they're still there");
	edwin::set(wb, edwin::make_owner(a));
	edwin::set(wb, edwin::owner{1, 1});
	check(gone == 2, "on_owner_gone isn't called from inside set()");
	check(process_until([&] { return gone == 3; }), "a window is told if the owner it's given doesn't exist");
	edwin::destroy(wb);
	edwin::destroy(wc);
	DestroyWindow(x);
}

auto is_quick(auto fn) -> bool {
	const auto start = std::chrono::steady_clock::now();
	fn();
	return std::chrono::steady_clock::now() - start < std::chrono::seconds{1};
}

// The owner's process has hung. Nothing which this one does may wait for it.
auto test_owner_hung_owner() -> void {
	auto other = other_process{};
	other.make_it_hang();
	edwin::window_config cfg;
	cfg.visible = edwin::show;
	cfg.owner   = edwin::make_owner(other.hwnd);
	edwin::window* wnd = nullptr;
	check(is_quick([&] { wnd = make_window(cfg); }), "a window can be made");
	check(is_quick([&] { for (auto i = 0; i < 50; i++) { edwin::process_messages(); Sleep(10); } }), "its messages can be processed");
	check(is_quick([&] { edwin::set(wnd, edwin::hide); edwin::set(wnd, edwin::show); }), "it can be hidden and shown");
	check(is_quick([&] { SetForegroundWindow(edwin::get_hwnd(*wnd)); edwin::process_messages(); }), "it can be activated");
	check(is_quick([&] { edwin::set(wnd, edwin::owner{}); edwin::set(wnd, cfg.owner); }), "its owner can be changed");
	check(is_quick([&] { edwin::destroy(wnd); }), "it can be destroyed");
}

// The process whose window belongs to one of this process's has hung. Nothing which this one does may wait for it.
auto test_owner_hung_owned() -> void {
	edwin::window_config cfg;
	cfg.visible = edwin::show;
	const auto wnd = make_window(cfg);
	const auto hwnd = edwin::get_hwnd(*wnd);
	auto other = other_process{hwnd};
	other.make_it_hang();
	check(is_quick([&] { SetForegroundWindow(hwnd); edwin::process_messages(); }), "the owner can be activated");
	check(is_quick([&] { SetWindowPos(hwnd, HWND_TOP, 20, 20, 300, 300, 0); edwin::process_messages(); }), "it can be moved");
	check(is_quick([&] { ShowWindow(hwnd, SW_MINIMIZE); edwin::process_messages(); }), "it can be minimised");
	check(is_quick([&] { ShowWindow(hwnd, SW_RESTORE); edwin::process_messages(); }), "it can be restored");
	check(is_quick([&] { edwin::destroy(wnd); edwin::process_messages(); }), "it can be destroyed");
	check(IsWindow(other.hwnd) != FALSE, "the window which belonged to it isn't destroyed with it");
}

} // namespace

auto main(int argc, const char* argv[]) -> int {
	const auto test = argc > 1 ? std::string_view{argv[1]} : std::string_view{};
	if      (test == "scale-unaware") { test_scale_unaware(); }
	else if (test == "scale-aware")   { test_scale_aware(); }
	else if (test == "dpi-changed")   { test_dpi_changed(); }
	else if (test == "resizable")     { test_resizable(); }
	else if (test == "properties")    { test_properties(); }
	else if (test == "close")         { test_close(); }
	else if (test == "owner-same-thread") { test_owner_same_thread(); }
	else if (test == "owner-process")     { test_owner_process(); }
	else if (test == "owner-hung-owner")  { test_owner_hung_owner(); }
	else if (test == "owner-hung-owned")  { test_owner_hung_owned(); }
	else if (test == "be-another-process" && argc > 3) {
		const auto handle = [](const char* text) { return reinterpret_cast<void*>(ULONG_PTR(std::strtoull(text, nullptr, 10))); };
		be_another_process(HWND(handle(argv[2])), handle(argv[3]));
	}
	else {
		std::fprintf(stderr, "Unknown test '%.*s'\n", int(test.size()), test.data());
		return EXIT_FAILURE;
	}
	return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
