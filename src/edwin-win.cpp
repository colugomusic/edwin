#define NOMINMAX
#include "dwmapi.h"
#include "edwin.hpp"
#include <memory>
#include <Windows.h>

namespace edwin {

static constexpr auto MIN_SIZE = 10;

struct window {
	HWND hwnd   = nullptr;
	HICON hicon = nullptr;
	bool user_resizing = false;
	fn::on_window_closed on_closed;
	fn::on_window_resized on_resized;
	fn::on_window_resizing on_resizing;
	fn::on_scale_changed on_scale_changed;
};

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
auto app_timer_proc(HWND hwnd, UINT msg, UINT_PTR id, DWORD time) -> void {
	if (app_frame_.fn) {
		app_frame_.fn();
	}
}

static
auto get_window(HWND hwnd) -> window* {
	return (window*)(GetWindowLongPtr(hwnd, GWLP_USERDATA));
}

static
auto wm_close(HWND hwnd, UINT msg, WPARAM w, LPARAM l) -> LRESULT {
	if (const auto wnd = get_window(hwnd)) {
		if (wnd->on_closed.fn) {
			wnd->on_closed.fn();
		}
		destroy(wnd);
	}
	return 0;
}

static
auto wm_create(HWND hwnd, UINT msg, WPARAM w, LPARAM l) -> LRESULT {
	auto* const create_params = (CREATESTRUCT*)(l);
	SetWindowLongPtr(hwnd, GWLP_USERDATA, (LONG_PTR)(create_params->lpCreateParams));
	return 0;
}

static
auto wm_destroy(HWND hwnd, UINT msg, WPARAM w, LPARAM l) -> LRESULT {
	if (const auto wnd = get_window(hwnd)) {
		delete wnd;
	}
	return 0;
}

static
auto wm_size(HWND hwnd, UINT msg, WPARAM w, LPARAM l) -> LRESULT {
	if (const auto wnd = get_window(hwnd)) {
		if (wnd->on_resized.fn && !wnd->user_resizing) {
			const auto type   = w;
			const auto width  = LOWORD(l);
			const auto height = HIWORD(l);
			wnd->on_resized.fn(size{width, height});
		}
	}
	return 0;
}

static
auto wm_sizing(HWND hwnd, UINT msg, WPARAM w, LPARAM l) -> LRESULT {
	if (const auto wnd = get_window(hwnd)) {
		if (wnd->on_resizing.fn) {
			RECT rect;
			GetClientRect(hwnd, &rect);
			const auto width  = rect.right - rect.left;
			const auto height = rect.bottom - rect.top;
			wnd->on_resizing.fn(size{width, height});
		}
	}
	return 0;
}

static
auto wm_enter_size_move(HWND hwnd, UINT msg, WPARAM w, LPARAM l) -> LRESULT {
	if (const auto wnd = get_window(hwnd)) {
		wnd->user_resizing = true;
	}
	return 0;
}

static
auto wm_exit_size_move(HWND hwnd, UINT msg, WPARAM w, LPARAM l) -> LRESULT {
	if (const auto wnd = get_window(hwnd)) {
		wnd->user_resizing = false;
		if (wnd->on_resized.fn) {
			RECT rect;
			GetClientRect(hwnd, &rect);
			const auto width  = rect.right - rect.left;
			const auto height = rect.bottom - rect.top;
			wnd->on_resized.fn(size{width, height});
		}
	}
	return 0;
}

// The window has moved to a monitor with a different DPI (only a per-monitor DPI-aware process gets this.) Whoever
// draws in it is told first, then the window is given the size which Windows suggests for it at the new DPI.
static
auto wm_dpi_changed(HWND hwnd, UINT msg, WPARAM w, LPARAM l) -> LRESULT {
	if (const auto wnd = get_window(hwnd)) {
		if (wnd->on_scale_changed.fn) {
			wnd->on_scale_changed.fn(to_scale(LOWORD(w)));
		}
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
		case WM_DESTROY:       { return wm_destroy(hwnd, msg, w, l); }
		case WM_DPICHANGED:    { return wm_dpi_changed(hwnd, msg, w, l); }
		case WM_ENTERSIZEMOVE: { return wm_enter_size_move(hwnd, msg, w, l); }
		case WM_EXITSIZEMOVE:  { return wm_exit_size_move(hwnd, msg, w, l); }
		case WM_SIZE:          { return wm_size(hwnd, msg, w, l); }
		case WM_SIZING:        { return wm_sizing(hwnd, msg, w, l); }
	}
	return DefWindowProc(hwnd, msg, w, l);
}

static
auto init_wndclass() -> WNDCLASS {
	const auto wndclass = WNDCLASS{
		.lpfnWndProc = wndproc,
		.hInstance = GetModuleHandle(nullptr),
		.lpszClassName = "edwin",
	};
	RegisterClass(&wndclass);
	return wndclass;
}

static
auto get_wndclass() -> std::string_view {
	static const auto wndclass = init_wndclass();
	return wndclass.lpszClassName;
}

// What a window which can be resized has which one which can't doesn't: a sizing border, and a maximize button.
static constexpr auto RESIZABLE_STYLE = LONG_PTR{WS_SIZEBOX | WS_MAXIMIZEBOX};

static
auto make_style(edwin::resizable resizable) -> DWORD {
	auto style = WS_OVERLAPPEDWINDOW;
	if (!resizable.value) {
		style &= ~RESIZABLE_STYLE;
	}
	return style;
}

static
auto make_hicon_mask(edwin::size size) -> HBITMAP {
	const auto width = size.width;
	const auto height = size.height;
	const auto mask = CreateBitmap(width, height, 1, 1, nullptr);
	return mask;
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
	if (icon.size.width <= 0 || icon.size.height <= 0) {
		return nullptr;
	}
	ICONINFO iconinfo;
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
	auto wnd = std::make_unique<window>();
	const auto exstyle = DWORD{0};
	const auto wndclass = get_wndclass();
	const auto title = cfg.title.value;
	const auto style = make_style(cfg.resizable);
	const auto x = std::max(0, cfg.position.x);
	const auto y = std::max(0, cfg.position.y);
	const auto w = std::max(MIN_SIZE, cfg.size.width);
	const auto h = std::max(MIN_SIZE, cfg.size.height);
	const auto parent = (HWND)(cfg.parent.value);
	const auto menu = (HMENU)(0);
	const auto hinstance = GetModuleHandleA(0);
	const auto create_params = wnd.get();
	wnd->hwnd = CreateWindowEx(exstyle, wndclass.data(), title.data(), style, x, y, w, h, parent, menu, hinstance, create_params);
	if (!wnd->hwnd) {
		return nullptr;
	}
	set(wnd.get(), cfg.on_closed);
	set(wnd.get(), cfg.on_resized);
	set(wnd.get(), cfg.on_resizing);
	set(wnd.get(), cfg.on_scale_changed);
	set(wnd.get(), cfg.icon);
	set(wnd.get(), cfg.visible);
	return wnd.release();
}

auto destroy(window* wnd) -> void {
	if (!wnd)       { return; }
	if (!wnd->hwnd) { return; }
	DestroyWindow(wnd->hwnd);
}

auto get_native_handle(const window& wnd) -> native_handle {
	return native_handle{wnd.hwnd};
}

auto get_hwnd(const window& wnd) -> HWND {
	return wnd.hwnd;
}

auto get_scale(const window& wnd) -> scale {
	return to_scale(get_dpi(wnd.hwnd));
}

auto set(window* wnd, edwin::icon icon) -> void {
	auto old_icon = wnd->hicon;
	wnd->hicon = make_hicon(icon);
	SendMessage(wnd->hwnd, WM_SETICON, ICON_BIG, (LPARAM)(wnd->hicon));
	SendMessage(wnd->hwnd, WM_SETICON, ICON_SMALL, (LPARAM)(wnd->hicon));
	if (old_icon) {
		DestroyIcon(old_icon);
	}
}

auto set(window* wnd, edwin::position position) -> void {
	SetWindowPos(wnd->hwnd, nullptr, position.x, position.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

auto set(window* wnd, edwin::position position, edwin::size size) -> void {
	set(wnd, position);
	set(wnd, size);
}

// The client area stays the same size (the sizing border makes the frame thicker.) A maximized window which can't be
// resized any more is restored first: it would have no way back.
auto set(window* wnd, edwin::resizable resizable) -> void {
	const auto has_style = (GetWindowLongPtr(wnd->hwnd, GWL_STYLE) & RESIZABLE_STYLE) == RESIZABLE_STYLE;
	if (has_style == resizable.value) {
		return;
	}
	if (!resizable.value && IsZoomed(wnd->hwnd)) {
		ShowWindow(wnd->hwnd, SW_RESTORE);
	}
	// (Read after the restore, which changes it.)
	const auto old_style = GetWindowLongPtr(wnd->hwnd, GWL_STYLE);
	const auto new_style = resizable.value ? (old_style | RESIZABLE_STYLE) : (old_style & ~RESIZABLE_STYLE);
	RECT client;
	GetClientRect(wnd->hwnd, &client);
	SetWindowLongPtr(wnd->hwnd, GWL_STYLE, new_style);
	SetWindowPos(wnd->hwnd, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
	if (!IsZoomed(wnd->hwnd)) {
		set(wnd, edwin::size{client.right - client.left, client.bottom - client.top});
	}
}

auto set(window* wnd, edwin::size size) -> void {
	RECT rect = {0, 0, size.width, size.height};
	const auto style    = GetWindowLong(wnd->hwnd, GWL_STYLE);
	const auto exstyle  = GetWindowLong(wnd->hwnd, GWL_EXSTYLE);
	const auto has_menu = GetMenu(wnd->hwnd) != nullptr;
	// The frame is bigger at a higher DPI (in a DPI-aware process.)
	AdjustWindowRectExForDpi(&rect, style, has_menu, exstyle, get_dpi(wnd->hwnd));
	size.width = rect.right - rect.left;
	size.height = rect.bottom - rect.top;
	SetWindowPos(wnd->hwnd, nullptr, 0, 0, size.width, size.height, SWP_NOMOVE | SWP_NOZORDER);
}

auto set(window* wnd, edwin::title title) -> void {
	SetWindowText(wnd->hwnd, title.value.data());
}

auto set(window* wnd, edwin::visible visible) -> void {
	ShowWindow(wnd->hwnd, visible.value ? SW_SHOW : SW_HIDE);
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

auto process_messages() -> void {
	auto msg = MSG{};
	while (PeekMessage(&msg, 0, 0, 0, PM_REMOVE)) {
		TranslateMessage(&msg);
		DispatchMessage(&msg);
	}
}

auto app_beg(edwin::fn::frame frame, edwin::frame_interval interval) -> void {
	app_schedule_stop_ = false;
	app_frame_ = frame;
	app_timer_ = SetTimer(nullptr, 1, interval.value.count(), app_timer_proc);
	auto msg = MSG{};
	while (GetMessage(&msg, 0, 0, 0)) {
		TranslateMessage(&msg);
		DispatchMessage(&msg);
		if (app_schedule_stop_) {
			return;
		}
	}
}

auto app_end() -> void {
	app_schedule_stop_ = true;
	if (app_timer_) {
		KillTimer(nullptr, app_timer_);
		app_timer_ = 0;
	}
}

} // edwin
