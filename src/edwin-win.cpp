#include "edwin-ext.hpp"
#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace edwin {

static constexpr auto MIN_SIZE = 10;

// Posted to a window whose owner turned out not to exist when it was set.
static constexpr auto WM_OWNER_GONE = UINT{WM_APP + 0x3ED};

// While a window has an owner, this timer checks up on the owner.
static constexpr auto OWNER_TIMER_ID          = UINT_PTR{0xED};
static constexpr auto OWNER_TIMER_INTERVAL_MS = UINT{250};

struct window {
	HWND hwnd   = nullptr; // Null if something other than edwin destroyed it.
	HICON hicon = nullptr;
	bool user_resizing = false;
	edwin::size size_before_user_resizing;
	bool want_visible       = false; // It's only actually visible if its owner isn't hiding it, too.
	bool owner_hidden       = false;
	bool owner_gone_pending = false; // WM_OWNER_GONE has been posted.
	bool made_topmost       = false; // It's only topmost because its owner is.
	HWND owner              = nullptr;
	DWORD owner_thread      = 0;
	HWND taskbar_hider      = nullptr; // See link_owner.
	fn::on_window_closed on_closed;
	fn::on_window_resized on_resized;
	fn::on_window_resizing on_resizing;
	fn::on_scale_changed on_scale_changed;
	fn::on_owner_gone on_owner_gone;
};

static std::vector<window*> windows_;

// The DPI which Windows calls 100% (a scale of 1.)
static constexpr auto STANDARD_DPI = 96;

static
auto get_dpi(HWND hwnd) -> UINT {
	// GetDpiForWindow says 96 for every window of a process which isn't DPI-aware (Windows scales them itself.)
	const auto dpi = GetDpiForWindow(hwnd);
	return dpi > 0 ? dpi : STANDARD_DPI;
}

static
auto to_scale(UINT dpi) -> edwin::scale {
	return {float(dpi) / float(STANDARD_DPI)};
}

static UINT_PTR app_timer_ = 0;
static fn::frame app_frame_;
static bool app_schedule_stop_ = false;

static
auto CALLBACK app_timer_proc(HWND, UINT, UINT_PTR, DWORD) -> void {
	// (A copy, because it may end the loop, or start another one.)
	if (const auto frame = app_frame_; frame.fn) {
		frame.fn();
	}
}

static
auto get_window(HWND hwnd) -> window* {
	return (window*)(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

// Calls a window's callback, if there is one. (A copy of it, because it may replace itself or destroy the window.)
template <typename Fn, typename... Args> static
auto call(const Fn& callback, Args... args) -> void {
	if (const auto copy = callback; copy.fn) {
		copy.fn(args...);
	}
}

static
auto get_client_size(HWND hwnd) -> edwin::size {
	RECT rect = {};
	GetClientRect(hwnd, &rect);
	return {int(rect.right - rect.left), int(rect.bottom - rect.top)};
}

// How much bigger the window is than its client area. (The frame is bigger at a higher DPI, in a DPI-aware process.)
static
auto get_frame_size(HWND hwnd) -> edwin::size {
	RECT rect = {};
	const auto style    = DWORD(GetWindowLongPtrW(hwnd, GWL_STYLE));
	const auto exstyle  = DWORD(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
	const auto has_menu = GetMenu(hwnd) != nullptr;
	AdjustWindowRectExForDpi(&rect, style, has_menu, exstyle, get_dpi(hwnd));
	return {int(rect.right - rect.left), int(rect.bottom - rect.top)};
}

// OWNERS //////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// The owner may belong to another process, and neither process may ever be able to hang the other. So if the owner
// belongs to another thread, it isn't made the window's native owner (that attaches the two threads' input queues to
// each other). Instead the window is moved above it, and hidden and shown with it, from here.
//
// Nothing in this section may call a function which sends a message to the owner. GetAncestor, GetWindow,
// GetWindowLongPtr (of a style), GetWindowThreadProcessId, IsIconic and IsWindow don't.

static HWINEVENTHOOK foreground_hook_ = nullptr;
static HWINEVENTHOOK minimize_hook_   = nullptr;
static HHOOK destroy_hook_            = nullptr;

static
auto is_alive(window* wnd) -> bool {
	return std::find(windows_.begin(), windows_.end(), wnd) != windows_.end();
}

static
auto is_topmost(HWND hwnd) -> bool {
	return (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
}

static
auto is_native_owner(const window& wnd) -> bool {
	return wnd.owner_thread == GetCurrentThreadId();
}

// Is the window hidden because of its owner? (If the owner is one of ours then it may be hidden because of its own.)
static
auto is_hidden_by_owner(const window& wnd) -> bool {
	if (!wnd.owner) {
		return false;
	}
	if (IsIconic(wnd.owner)) {
		return true;
	}
	const auto is_owner = [&wnd](const window* w) { return w->hwnd == wnd.owner; };
	const auto pos      = std::find_if(windows_.begin(), windows_.end(), is_owner);
	return pos != windows_.end() && (*pos)->owner_hidden;
}

static
auto apply_visibility(window* wnd, int show_command) -> void {
	const auto visible = wnd->want_visible && !wnd->owner_hidden;
	// (Showing a window which is already visible activates it, if that's what the command does.)
	if (visible != (IsWindowVisible(wnd->hwnd) != FALSE) || (visible && show_command == SW_SHOW)) {
		ShowWindow(wnd->hwnd, visible ? show_command : SW_HIDE);
	}
}

// Those of the owner's windows which are below it, from the top down. (Windows itself sees to it that there are none, if
// it's their native owner.)
static
auto get_windows_below_owner(HWND owner) -> std::vector<HWND> {
	struct search { HWND owner; bool passed_owner; std::vector<HWND> found; };
	auto s = search{owner, false, {}};
	EnumWindows([](HWND hwnd, LPARAM l) -> BOOL {
		auto& s = *reinterpret_cast<search*>(l);
		if (hwnd == s.owner) {
			s.passed_owner = true;
		}
		else if (s.passed_owner) {
			const auto matches = [&](const window* w) { return w->hwnd == hwnd && w->owner == s.owner; };
			if (std::any_of(windows_.begin(), windows_.end(), matches)) {
				s.found.push_back(hwnd);
			}
		}
		return TRUE;
	}, reinterpret_cast<LPARAM>(&s));
	return std::move(s.found);
}

// Puts any of the owner's windows which are below it directly above it, in the order they were already in. (Not at the
// top, which would cover the owner's own dialogs.)
static
auto raise_above_owner(HWND owner) -> void {
	static constexpr auto FLAGS = UINT{SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE};
	const auto owner_topmost = is_topmost(owner);
	for (const auto wnd : std::vector{windows_}) {
		if (!is_alive(wnd) || wnd->owner != owner) {
			continue;
		}
		if (owner_topmost && !is_topmost(wnd->hwnd)) {
			wnd->made_topmost = true;
			SetWindowPos(wnd->hwnd, HWND_TOPMOST, 0, 0, 0, 0, FLAGS);
		}
		else if (!owner_topmost && wnd->made_topmost) {
			wnd->made_topmost = false;
			SetWindowPos(wnd->hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, FLAGS);
		}
	}
	for (const auto hwnd : get_windows_below_owner(owner)) {
		const auto above_owner = GetWindow(owner, GW_HWNDPREV);
		if (above_owner && is_topmost(above_owner) == owner_topmost) {
			SetWindowPos(hwnd, above_owner, 0, 0, 0, 0, FLAGS);
			continue;
		}
		// The owner is at the top (apart from topmost windows, if it isn't one.)
		SetWindowPos(hwnd, owner_topmost ? HWND_TOPMOST : HWND_TOP, 0, 0, 0, 0, FLAGS);
		const auto still_below = get_windows_below_owner(owner);
		if (!owner_topmost && std::find(still_below.begin(), still_below.end(), hwnd) != still_below.end()) {
			// Windows may not let a background process put a window above the foreground one like that. This it does.
			SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, FLAGS);
			SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, FLAGS);
		}
	}
}

// Shows or hides the window, and puts it above its owner, as things are now.
static
auto place(window* wnd, int show_command) -> void {
	const auto owner = wnd->owner;
	apply_visibility(wnd, show_command);
	// (Showing it may have called a callback which destroyed it.)
	if (is_alive(wnd) && owner && wnd->owner == owner && !wnd->owner_hidden) {
		raise_above_owner(owner);
	}
}

static auto unlink_owner(window* wnd) -> void;

// Makes sure that the window is where it should be with respect to its owner, and that there still is one.
// `owner_minimized` is given if it's known. (When we hear that the owner is being minimised it may not have been yet.)
static
auto follow_owner(window* wnd, std::optional<bool> owner_minimized = std::nullopt) -> void {
	if (!wnd->hwnd || !wnd->owner) {
		return;
	}
	// (If the thread is a different one then it's a different window which has been given the same handle.)
	if (!IsWindow(wnd->owner) || GetWindowThreadProcessId(wnd->owner, nullptr) != wnd->owner_thread) {
		unlink_owner(wnd);
		call(wnd->on_owner_gone);
		return;
	}
	wnd->owner_hidden = owner_minimized.value_or(is_hidden_by_owner(*wnd));
	place(wnd, SW_SHOWNA);
}

// Something happened to a window which may be the owner of some of ours.
static
auto CALLBACK on_win_event(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG object, LONG, DWORD, DWORD) -> void {
	if (!hwnd || object != OBJID_WINDOW) {
		return;
	}
	auto minimized = std::optional<bool>{};
	if (event == EVENT_SYSTEM_MINIMIZESTART) { minimized = true; }
	if (event == EVENT_SYSTEM_MINIMIZEEND)   { minimized = false; }
	for (const auto wnd : std::vector{windows_}) {
		if (is_alive(wnd) && wnd->owner == hwnd) {
			follow_owner(wnd, minimized);
		}
	}
}

// A window of this thread is about to be destroyed. Windows would destroy the ones it natively owns along with it, so
// they're taken away from it first.
static
auto CALLBACK on_cbt_event(int code, WPARAM w, LPARAM l) -> LRESULT {
	if (code == HCBT_DESTROYWND) {
		for (const auto wnd : std::vector{windows_}) {
			if (is_alive(wnd) && wnd->hwnd && wnd->owner == HWND(w)) {
				unlink_owner(wnd);
				if (is_alive(wnd) && wnd->hwnd) {
					wnd->owner_gone_pending = true;
					PostMessageW(wnd->hwnd, WM_OWNER_GONE, 0, 0);
				}
			}
		}
	}
	return CallNextHookEx(nullptr, code, w, l);
}

// The hooks are only there while there's a window with an owner.
static
auto update_hooks() -> void {
	const auto needed = std::any_of(windows_.begin(), windows_.end(), [](const window* w) { return w->owner != nullptr; });
	if (needed && !destroy_hook_) {
		// Every process's events, because it isn't documented which thread these are said to come from. They're rare.
		foreground_hook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, on_win_event, 0, 0, WINEVENT_OUTOFCONTEXT);
		minimize_hook_   = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr, on_win_event, 0, 0, WINEVENT_OUTOFCONTEXT);
		destroy_hook_    = SetWindowsHookExW(WH_CBT, on_cbt_event, nullptr, GetCurrentThreadId());
	}
	if (!needed && destroy_hook_) {
		if (foreground_hook_) { UnhookWinEvent(std::exchange(foreground_hook_, nullptr)); }
		if (minimize_hook_)   { UnhookWinEvent(std::exchange(minimize_hook_, nullptr)); }
		UnhookWindowsHookEx(std::exchange(destroy_hook_, nullptr));
	}
}

static
auto set_native_owner(window* wnd, HWND owner) -> void {
	// The taskbar only looks at whether a window has an owner when it's shown.
	if (IsWindowVisible(wnd->hwnd)) {
		ShowWindow(wnd->hwnd, SW_HIDE);
	}
	SetWindowLongPtrW(wnd->hwnd, GWLP_HWNDPARENT, LONG_PTR(owner));
	// A window with no taskbar button has no good place to be minimised to.
	const auto style = GetWindowLongPtrW(wnd->hwnd, GWL_STYLE);
	SetWindowLongPtrW(wnd->hwnd, GWL_STYLE, owner ? (style & ~LONG_PTR{WS_MINIMIZEBOX}) : (style | WS_MINIMIZEBOX));
	SetWindowPos(wnd->hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

static
auto link_owner(window* wnd, HWND owner) -> void {
	wnd->owner        = owner;
	wnd->owner_thread = GetWindowThreadProcessId(owner, nullptr);
	auto native_owner = owner;
	if (!is_native_owner(*wnd)) {
		// A window which natively belongs to another one has no taskbar button, even if the other one is never shown.
		// (WS_EX_TOOLWINDOW would do that too, but it changes how the window looks.)
		if (!wnd->taskbar_hider) {
			wnd->taskbar_hider = CreateWindowExW(0, L"STATIC", nullptr, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
		}
		native_owner = wnd->taskbar_hider;
	}
	update_hooks();
	SetTimer(wnd->hwnd, OWNER_TIMER_ID, OWNER_TIMER_INTERVAL_MS, nullptr);
	set_native_owner(wnd, native_owner);
	wnd->owner_hidden = is_hidden_by_owner(*wnd);
}

// Makes it an independent window (which is shown, if it was only hidden because of its owner.)
static
auto unlink_owner(window* wnd) -> void {
	const auto was_foreground = GetForegroundWindow() == wnd->hwnd;
	wnd->owner        = nullptr;
	wnd->owner_hidden = false;
	KillTimer(wnd->hwnd, OWNER_TIMER_ID);
	set_native_owner(wnd, nullptr);
	if (std::exchange(wnd->made_topmost, false)) {
		SetWindowPos(wnd->hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
	update_hooks();
	apply_visibility(wnd, was_foreground ? SW_SHOW : SW_SHOWNA);
}

// Would the window end up being its own owner?
static
auto is_owned_by(HWND hwnd, HWND owner) -> bool {
	// (There can't be a loop already, but it's not worth hanging over.)
	for (auto i = 0; hwnd && i < 100; i++) {
		if (hwnd == owner) {
			return true;
		}
		const auto pos = std::find_if(windows_.begin(), windows_.end(), [hwnd](const window* w) { return w->hwnd == hwnd; });
		hwnd = pos != windows_.end() && (*pos)->owner ? (*pos)->owner : GetWindow(hwnd, GW_OWNER);
	}
	return false;
}

// MESSAGES ////////////////////////////////////////////////////////////////////////////////////////////////////////////

static
auto wm_close(HWND hwnd, UINT, WPARAM, LPARAM) -> LRESULT {
	if (const auto wnd = get_window(hwnd)) {
		set(wnd, hide);
		if (is_alive(wnd)) {
			call(wnd->on_closed);
		}
	}
	return 0;
}

static
auto wm_create(HWND hwnd, UINT, WPARAM, LPARAM l) -> LRESULT {
	auto* const create_params = (CREATESTRUCTW*)(l);
	SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)(create_params->lpCreateParams));
	return 0;
}

// The last message a window gets. If it's still connected to its edwin::window then it's not destroy() which is
// destroying it, but something else. destroy() still has to be called for it.
static
auto wm_nc_destroy(HWND hwnd, UINT msg, WPARAM w, LPARAM l) -> LRESULT {
	if (const auto wnd = get_window(hwnd)) {
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
		wnd->hwnd  = nullptr;
		wnd->owner = nullptr;
		update_hooks();
	}
	return DefWindowProcW(hwnd, msg, w, l);
}

static
auto wm_owner_gone(HWND hwnd, UINT, WPARAM, LPARAM) -> LRESULT {
	if (const auto wnd = get_window(hwnd); wnd && std::exchange(wnd->owner_gone_pending, false)) {
		call(wnd->on_owner_gone);
	}
	return 0;
}

static
auto wm_timer(HWND hwnd, UINT msg, WPARAM w, LPARAM l) -> LRESULT {
	if (const auto wnd = get_window(hwnd); wnd && w == OWNER_TIMER_ID) {
		follow_owner(wnd);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, w, l);
}

static
auto wm_size(HWND hwnd, UINT, WPARAM w, LPARAM l) -> LRESULT {
	// (A minimised window's size is said to be 0x0.)
	if (const auto wnd = get_window(hwnd); wnd && !wnd->user_resizing && w != SIZE_MINIMIZED) {
		call(wnd->on_resized, size{LOWORD(l), HIWORD(l)});
	}
	return 0;
}

static
auto wm_sizing(HWND hwnd, UINT, WPARAM, LPARAM l) -> LRESULT {
	if (const auto wnd = get_window(hwnd)) {
		// This is the size which the window is about to be. (Its client area is still the size it was.)
		const auto rect  = reinterpret_cast<const RECT*>(l);
		const auto frame = get_frame_size(hwnd);
		const auto width  = int(rect->right - rect->left) - frame.width;
		const auto height = int(rect->bottom - rect->top) - frame.height;
		call(wnd->on_resizing, size{std::max(0, width), std::max(0, height)});
	}
	return TRUE;
}

static
auto wm_enter_size_move(HWND hwnd, UINT, WPARAM, LPARAM) -> LRESULT {
	if (const auto wnd = get_window(hwnd)) {
		wnd->user_resizing = true;
		wnd->size_before_user_resizing = get_client_size(hwnd);
	}
	return 0;
}

static
auto wm_exit_size_move(HWND hwnd, UINT, WPARAM, LPARAM) -> LRESULT {
	if (const auto wnd = get_window(hwnd)) {
		wnd->user_resizing = false;
		const auto before = wnd->size_before_user_resizing;
		const auto after  = get_client_size(hwnd);
		// (It may only have been moved.)
		if (after.width != before.width || after.height != before.height) {
			call(wnd->on_resized, after);
		}
	}
	return 0;
}

// The window has moved to a monitor with a different DPI (only a per-monitor DPI-aware process gets this.) Whoever
// draws in it is told first, then the window is given the size which Windows suggests for it at the new DPI.
static
auto wm_dpi_changed(HWND hwnd, UINT, WPARAM w, LPARAM l) -> LRESULT {
	if (const auto wnd = get_window(hwnd)) {
		call(wnd->on_scale_changed, to_scale(LOWORD(w)));
	}
	// (The callback may have destroyed the window.)
	if (IsWindow(hwnd)) {
		if (const auto suggested = reinterpret_cast<const RECT*>(l)) {
			SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, suggested->right - suggested->left, suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
		}
	}
	return 0;
}

static
auto CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) -> LRESULT {
	switch (msg) {
		case WM_CLOSE:         { return wm_close(hwnd, msg, w, l); }
		case WM_CREATE:        { return wm_create(hwnd, msg, w, l); }
		case WM_DPICHANGED:    { return wm_dpi_changed(hwnd, msg, w, l); }
		case WM_ENTERSIZEMOVE: { return wm_enter_size_move(hwnd, msg, w, l); }
		case WM_EXITSIZEMOVE:  { return wm_exit_size_move(hwnd, msg, w, l); }
		case WM_NCDESTROY:     { return wm_nc_destroy(hwnd, msg, w, l); }
		case WM_OWNER_GONE:    { return wm_owner_gone(hwnd, msg, w, l); }
		case WM_SIZE:          { return wm_size(hwnd, msg, w, l); }
		case WM_SIZING:        { return wm_sizing(hwnd, msg, w, l); }
		case WM_TIMER:         { return wm_timer(hwnd, msg, w, l); }
	}
	return DefWindowProcW(hwnd, msg, w, l);
}

// The module (EXE or DLL) which this code is in. There may be others in the process with an edwin of their own.
static
auto get_module() -> HMODULE {
	HMODULE out = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&wndproc), &out);
	return out;
}

// (Each module's class is separate, because it has its own wndproc.)
static
auto get_wndclass_name() -> const wchar_t* {
	static const auto name = L"edwin-" + std::to_wstring(reinterpret_cast<ULONG_PTR>(get_module()));
	return name.c_str();
}

static
auto register_wndclass() -> bool {
	auto wndclass = WNDCLASSW{};
	wndclass.lpfnWndProc   = wndproc;
	wndclass.hInstance     = get_module();
	wndclass.hCursor       = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
	wndclass.hbrBackground = HBRUSH(COLOR_WINDOW + 1);
	wndclass.lpszClassName = get_wndclass_name();
	return RegisterClassW(&wndclass) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

static
auto to_wide(std::string_view utf8) -> std::wstring {
	const auto count = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), int(utf8.size()), nullptr, 0);
	auto out = std::wstring(size_t(count), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.data(), int(utf8.size()), out.data(), count);
	return out;
}

// What a window which can be resized has which one which can't doesn't: a sizing border, and a maximize button.
static constexpr auto RESIZABLE_STYLE = LONG_PTR{WS_SIZEBOX | WS_MAXIMIZEBOX};

static
auto make_style(edwin::resizable resizable) -> DWORD {
	auto style = DWORD{WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN};
	if (!resizable.value) {
		style &= ~DWORD(RESIZABLE_STYLE);
	}
	return style;
}

static
auto make_hicon_mask(edwin::size size) -> HBITMAP {
	// Nothing is masked out: the colour bitmap's alpha channel says what's transparent. (Each row is a whole number of
	// 16-bit words.)
	const auto bits = std::vector<BYTE>(size_t((size.width + 15) / 16) * 2 * size_t(size.height));
	return CreateBitmap(size.width, size.height, 1, 1, bits.data());
}

static
auto make_hicon_color(edwin::icon icon) -> HBITMAP {
	const auto hdc = GetDC(nullptr);
	BITMAPINFO bmi = {};
	bmi.bmiHeader.biSize        = sizeof(bmi.bmiHeader);
	bmi.bmiHeader.biWidth       = icon.size.width;
	bmi.bmiHeader.biHeight      = -icon.size.height;
	bmi.bmiHeader.biPlanes      = 1;
	bmi.bmiHeader.biBitCount    = 32;
	bmi.bmiHeader.biCompression = BI_RGB;
	void* dib_pixels = nullptr;
	const auto bitmap = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &dib_pixels, nullptr, 0);
	if (!bitmap) {
		ReleaseDC(nullptr, hdc);
		return nullptr;
	}
	for (auto y = 0; y < icon.size.height; y++) {
		for (auto x = 0; x < icon.size.width; x++) {
			const auto i = y * icon.size.width + x;
			const auto r = icon.pixels[i].r;
			const auto g = icon.pixels[i].g;
			const auto b = icon.pixels[i].b;
			const auto a = icon.pixels[i].a;
			const auto index = (y * icon.size.width + x) * 4;
			reinterpret_cast<BYTE*>(dib_pixels)[index + 0] = static_cast<BYTE>(b);
			reinterpret_cast<BYTE*>(dib_pixels)[index + 1] = static_cast<BYTE>(g);
			reinterpret_cast<BYTE*>(dib_pixels)[index + 2] = static_cast<BYTE>(r);
			reinterpret_cast<BYTE*>(dib_pixels)[index + 3] = static_cast<BYTE>(a);
		}
	}
	ReleaseDC(nullptr, hdc);
	return bitmap;
}

static
auto make_hicon(edwin::icon icon) -> HICON {
	auto iconinfo = ICONINFO{};
	iconinfo.fIcon    = TRUE;
	iconinfo.hbmMask  = make_hicon_mask(icon.size);
	iconinfo.hbmColor = make_hicon_color(icon);
	if (!iconinfo.hbmMask || !iconinfo.hbmColor) {
		if (iconinfo.hbmMask)  { DeleteObject(iconinfo.hbmMask); }
		if (iconinfo.hbmColor) { DeleteObject(iconinfo.hbmColor); }
		return nullptr;
	}
	const auto hicon = CreateIconIndirect(&iconinfo);
	DeleteObject(iconinfo.hbmMask);
	DeleteObject(iconinfo.hbmColor);
	return hicon;
}

auto create(window_config cfg) -> window* {
	if (!register_wndclass()) {
		return nullptr;
	}
	auto wnd = std::make_unique<window>();
	const auto title = to_wide(cfg.title.value);
	const auto style = make_style(cfg.resizable);
	// The size is set afterwards: what it has to be depends on the DPI of the monitor which the window turns up on.
	const auto hwnd = CreateWindowExW(0, get_wndclass_name(), title.c_str(), style, cfg.position.x, cfg.position.y, MIN_SIZE, MIN_SIZE, nullptr, nullptr, get_module(), wnd.get());
	if (!hwnd) {
		return nullptr;
	}
	wnd->hwnd = hwnd;
	windows_.push_back(wnd.get());
	set(wnd.get(), cfg.size);
	set(wnd.get(), std::move(cfg.on_closed));
	set(wnd.get(), std::move(cfg.on_resized));
	set(wnd.get(), std::move(cfg.on_resizing));
	set(wnd.get(), std::move(cfg.on_scale_changed));
	set(wnd.get(), std::move(cfg.on_owner_gone));
	set(wnd.get(), cfg.icon);
	set(wnd.get(), cfg.owner);
	set(wnd.get(), cfg.visible);
	return wnd.release();
}

auto destroy(window* wnd) -> void {
	if (!wnd) { return; }
	if (wnd->hwnd) {
		// (While it's still in the list, so that the windows it owns are taken away from it: see on_cbt_event.)
		SetWindowLongPtrW(wnd->hwnd, GWLP_USERDATA, 0);
		DestroyWindow(wnd->hwnd);
	}
	std::erase(windows_, wnd);
	update_hooks();
	if (wnd->taskbar_hider) { DestroyWindow(wnd->taskbar_hider); }
	if (wnd->hicon)         { DestroyIcon(wnd->hicon); }
	delete wnd;
	if (windows_.empty()) {
		// The module may be about to be unloaded, and the wndproc with it.
		UnregisterClassW(get_wndclass_name(), get_module());
	}
}

auto get_native_handle(const window& wnd) -> native_handle {
	return native_handle{wnd.hwnd};
}

auto get_hwnd(const window& wnd) -> HWND {
	return wnd.hwnd;
}

auto make_owner(HWND hwnd) -> owner {
	auto process = DWORD{0};
	GetWindowThreadProcessId(hwnd, &process);
	return {std::uint64_t(reinterpret_cast<ULONG_PTR>(hwnd)), process};
}

auto make_owner(const window& wnd) -> owner {
	return make_owner(wnd.hwnd);
}

auto get_scale(const window& wnd) -> scale {
	return to_scale(get_dpi(wnd.hwnd));
}

auto set(window* wnd, edwin::icon icon) -> void {
	const auto is_empty = icon.size.width <= 0 || icon.size.height <= 0;
	if (!is_empty && icon.pixels.size() < size_t(icon.size.width) * size_t(icon.size.height)) {
		return;
	}
	const auto old_icon = std::exchange(wnd->hicon, is_empty ? nullptr : make_hicon(icon));
	SendMessageW(wnd->hwnd, WM_SETICON, ICON_BIG, (LPARAM)(wnd->hicon));
	SendMessageW(wnd->hwnd, WM_SETICON, ICON_SMALL, (LPARAM)(wnd->hicon));
	if (old_icon) {
		DestroyIcon(old_icon);
	}
}

auto set(window* wnd, edwin::owner owner) -> void {
	if (!wnd->hwnd) { return; }
	wnd->owner_gone_pending = false;
	const auto given = HWND(ULONG_PTR(owner.window));
	// (If it was given a child window then it belongs to the top-level window which that's in.)
	auto hwnd = given ? GetAncestor(given, GA_ROOT) : nullptr;
	const auto gone = given && !hwnd;
	if (hwnd && is_owned_by(hwnd, wnd->hwnd)) {
		hwnd = nullptr;
	}
	if (hwnd && hwnd == wnd->owner) {
		return;
	}
	if (wnd->owner) {
		unlink_owner(wnd);
	}
	if (hwnd) {
		const auto was_foreground = GetForegroundWindow() == wnd->hwnd;
		link_owner(wnd, hwnd);
		place(wnd, was_foreground ? SW_SHOW : SW_SHOWNA);
	}
	if (gone) {
		wnd->owner_gone_pending = true;
		PostMessageW(wnd->hwnd, WM_OWNER_GONE, 0, 0);
	}
}

auto set(window* wnd, edwin::position position) -> void {
	SetWindowPos(wnd->hwnd, nullptr, position.x, position.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

auto set(window* wnd, edwin::position position, edwin::size size) -> void {
	set(wnd, position);
	set(wnd, size);
}

// The client area stays the same size (the sizing border makes the frame thicker.) A maximized window which can't be
// resized any more is restored first: it would have no way back.
auto set(window* wnd, edwin::resizable resizable) -> void {
	const auto has_style = (GetWindowLongPtrW(wnd->hwnd, GWL_STYLE) & RESIZABLE_STYLE) == RESIZABLE_STYLE;
	if (has_style == resizable.value) {
		return;
	}
	if (!resizable.value && IsZoomed(wnd->hwnd)) {
		ShowWindow(wnd->hwnd, SW_RESTORE);
	}
	// (Read after the restore, which changes it.)
	const auto old_style = GetWindowLongPtrW(wnd->hwnd, GWL_STYLE);
	const auto new_style = resizable.value ? (old_style | RESIZABLE_STYLE) : (old_style & ~RESIZABLE_STYLE);
	const auto client = get_client_size(wnd->hwnd);
	SetWindowLongPtrW(wnd->hwnd, GWL_STYLE, new_style);
	SetWindowPos(wnd->hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
	if (!IsZoomed(wnd->hwnd)) {
		set(wnd, client);
	}
}

auto set(window* wnd, edwin::size size) -> void {
	const auto frame  = get_frame_size(wnd->hwnd);
	const auto width  = std::max(MIN_SIZE, size.width) + frame.width;
	const auto height = std::max(MIN_SIZE, size.height) + frame.height;
	SetWindowPos(wnd->hwnd, nullptr, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

auto set(window* wnd, edwin::title title) -> void {
	SetWindowTextW(wnd->hwnd, to_wide(title.value).c_str());
}

auto set(window* wnd, edwin::visible visible) -> void {
	if (!wnd->hwnd) { return; }
	wnd->want_visible = visible.value;
	wnd->owner_hidden = is_hidden_by_owner(*wnd);
	place(wnd, SW_SHOW);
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

auto process_messages() -> void {
	auto msg = MSG{};
	while (PeekMessageW(&msg, 0, 0, 0, PM_REMOVE)) {
		if (msg.message == WM_QUIT) {
			// This is for the loop which called us, not for us.
			PostQuitMessage(int(msg.wParam));
			return;
		}
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
}

auto app_beg(edwin::fn::frame frame, edwin::frame_interval interval) -> void {
	app_schedule_stop_ = false;
	app_frame_ = std::move(frame);
	app_timer_ = SetTimer(nullptr, 0, UINT(std::max<long long>(0, interval.value.count())), app_timer_proc);
	auto msg = MSG{};
	// (GetMessage returns -1 if it fails.)
	while (!app_schedule_stop_ && GetMessageW(&msg, 0, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	app_end();
	app_frame_ = {};
}

auto app_end() -> void {
	app_schedule_stop_ = true;
	if (app_timer_) {
		KillTimer(nullptr, app_timer_);
		app_timer_ = 0;
	}
}

} // edwin
