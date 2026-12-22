#pragma once

#include "edwin.hpp"

#if defined(_WIN32) ////////////////////////////////////////////////////////

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace edwin {

[[nodiscard]] auto get_hwnd(const window& w) -> HWND;
[[nodiscard]] auto make_owner(HWND hwnd) -> owner;

} // edwin

#endif

#if defined(__linux__) /////////////////////////////////////////////////////

#include <X11/Xlib.h>

namespace edwin {

[[nodiscard]] auto get_xwindow(const window& w) -> Window;
[[nodiscard]] auto make_owner(Window xwindow) -> owner;

} // edwin

#endif

#if defined(__APPLE__) /////////////////////////////////////////////////////

#include <Cocoa/Cocoa.h>

namespace edwin {

[[nodiscard]] auto get_nsview(const window& w) -> NSView*;
[[nodiscard]] auto get_nswindow(const window& w) -> NSWindow*;
[[nodiscard]] auto make_owner(NSWindow* nswindow) -> owner;

} // edwin

#endif
