#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>

namespace edwin {

struct window;
struct frame_interval { std::chrono::milliseconds value = std::chrono::milliseconds{100}; };
struct native_handle  { void* value = nullptr; };
struct position       { int x = 0; int y = 0; }; 
struct resizable      { bool value = false; };
struct scale          { float value = 1.0f; };
struct size           { int width = 0; int height = 0; }; 
struct title          { std::string_view value; };
struct rgba           { std::byte r{}, g{}, b{}, a{}; };
struct icon           { edwin::size size; std::span<const rgba> pixels; }; // There must be width * height pixels.
struct visible        { bool value = false; };

// Identifies a window which another window can belong to (see set(window*, owner)). It may be in another process: these
// are plain integers so that they can be sent there. Use make_owner to get one.
struct owner {
	std::uint64_t window  = 0; // Windows: HWND. Linux: Window (XID). macOS: window number (NSWindow.windowNumber).
	std::uint64_t process = 0; // Process ID. Only used on macOS, and only needed there if there's no window number.
};

inline constexpr auto show = visible{true};
inline constexpr auto hide = visible{false};

namespace sig {
using frame              = void();
using on_window_closed   = void();
using on_window_resized  = void(edwin::size size);
using on_window_resizing = void(edwin::size size);
using on_scale_changed   = void(edwin::scale scale);
using on_owner_gone      = void();
} // sig

namespace fn {
struct frame              { std::function<sig::frame> fn; };
struct on_window_closed   { std::function<sig::on_window_closed> fn; };
struct on_window_resized  { std::function<sig::on_window_resized> fn; };
struct on_window_resizing { std::function<sig::on_window_resizing> fn; };
struct on_scale_changed   { std::function<sig::on_scale_changed> fn; };
struct on_owner_gone      { std::function<sig::on_owner_gone> fn; };
} // fn

// Any of these fields can be left defaulted.
// Any of these fields can be changed after the window is created, using the set(...) functions.
struct window_config {
	// Function to call when the user closes the window. The window has been hidden, but it still exists: destroy() has to
	// be called for it sooner or later (this function may do that), or it can be shown again.
	edwin::fn::on_window_closed on_closed;
	edwin::fn::on_window_resized on_resized;   // Function to call after the window is resized (when the user finishes, if it's the user who's resizing it.)
	edwin::fn::on_window_resizing on_resizing; // Function to call while the user is resizing the window.
	edwin::fn::on_scale_changed on_scale_changed; // Function to call when the window's scale changes (see get_scale.)
	edwin::fn::on_owner_gone on_owner_gone;    // Function to call when the window's owner no longer exists (see set(window*, owner).)
	edwin::icon icon;                          // Icon to associate with the window, in 32-bit RGBA format.
	edwin::owner owner;                        // The window which this one belongs to, if any (see set(window*, owner).)
	edwin::position position;                  // Initial position of the window's top left corner, from the top left of the primary display.
	edwin::resizable resizable;                // Should the user be able to resize the window?
	edwin::size size;                          // Initial size of the window's content (without its title bar and borders.)
	edwin::title title;                        // Title text of the window, in UTF-8.
	edwin::visible visible;                    // Should the window be initially visible?
};

              // If your brain is more object-oriented, check out edwin-object.hpp for an RAII wrapper.
              // create() returns nullptr if it fails. Every window it makes has to be destroyed with destroy(), including
              // one which the user has closed. Any callback may destroy any window.
              // Everything has to be called from one thread (on macOS, the main thread.)
[[nodiscard]] auto create(window_config cfg) -> window*;
              auto destroy(window* wnd) -> void;

              // Return the native handle for the window.
              // Windows: HWND
              // Linux: Window
              // macOS: NSView
              // Also look at edwin-ext.hpp for platform-specific functions.
[[nodiscard]] auto get_native_handle(const window& wnd) -> native_handle;

              // Return the window's scale: how many of the display's pixels there are for each unit of size, compared
              // with a display of the platform's standard density. Something drawn in the window (e.g. a plugin's
              // editor) should be drawn this much bigger to look the right size. 1 means no scaling.
              // Windows: the DPI of the window's monitor / 96. This only means anything if the process is per-monitor
              //          DPI-aware (otherwise Windows scales the window itself, and the scale is always 1.) Sizes are in
              //          physical pixels then.
              //          on_scale_changed is called when the window moves to a monitor with a different DPI
              //          (WM_DPICHANGED), before the window is given the size Windows suggests for it there.
              // macOS:   the window's backingScaleFactor (device pixels per point.) Sizes are in points, which macOS
              //          scales itself, so this is just for information.
              //          on_scale_changed is called when the backing scale factor changes (e.g. the window moves to a
              //          display with a different one.)
              // Linux:   X11 has no scale for each window. This is the desktop's: the Xft.dpi X resource / 96 (the
              //          setting which desktops and toolkits use for scaling), or 1 if it isn't set.
              //          on_scale_changed is called for every window when it changes.
[[nodiscard]] auto get_scale(const window& wnd) -> scale;

              // Return what identifies this window as an owner, to pass to set(window*, owner) in this process or another.
              // edwin-ext.hpp has the same for native windows.
[[nodiscard]] auto make_owner(const window& wnd) -> owner;

              // Make the window belong to another top-level window, which may be in another process. While it does:
              // - It stays above its owner, but not above other applications' windows.
              // - It's hidden while its owner is minimised.
              // - It has no taskbar button of its own.
              // An owner with no window (owner{}) makes it an independent window again. The owner isn't affected in any
              // way, and neither process has to wait for the other: if one hangs, the other carries on.
              //
              // If the owner is destroyed (or its process ends, or it didn't exist to begin with) then the window becomes
              // independent, and on_owner_gone is called. The window isn't destroyed. on_owner_gone is never called from
              // inside create() or set().
              //
              // All of this relies on messages being processed (see below.)
              //
              // Windows: If the owner belongs to the same thread then this is an ordinary owned window. If not, a native
              //          owner would tie the two threads' input together (so that one could hang the other), so edwin
              //          follows the owner itself. It does that after the fact, so there may be a brief flicker when
              //          the owner comes to the front. Clicking the window doesn't bring its owner forward with it.
              //          The window has no minimise button while it has an owner.
              // Linux:   This is up to the window manager (it's told with WM_TRANSIENT_FOR and
              //          _NET_WM_STATE_SKIP_TASKBAR). The usual ones do all of the above. Tiling ones may differ. The
              //          window manager also decides what showing a window does while its owner is minimised.
              // macOS:   If the owner is in the same process then this is a child window (NSWindow addChildWindow:), which
              //          also moves when its owner is moved. If not, it's a floating window which is hidden while neither
              //          the owner's application nor this one is the active one. (There's no way to put it directly
              //          above another application's window.) Without a window number, only the owner's application is
              //          followed. A process which shouldn't have a Dock icon should set its activation policy to
              //          NSApplicationActivationPolicyAccessory before calling app_beg().
              auto set(window* wnd, edwin::owner owner) -> void;
              auto set(window* wnd, fn::on_owner_gone cb) -> void;

              // Set the icon for the window. An empty icon removes it. One with too few pixels is ignored.
              // Windows: It will show up in the title bar.
              // Linux: I don't know if it works because my window manager doesn't actually have window icons.
              // macOS: This is a no-op because having individual window icons isn't really a thing AFAIK.
              auto set(window* wnd, edwin::icon icon) -> void;
              
              // Other properties.
              auto set(window* wnd, edwin::position position) -> void;
              auto set(window* wnd, edwin::position position, edwin::size size) -> void;
              auto set(window* wnd, edwin::resizable resizable) -> void;
              auto set(window* wnd, edwin::size size) -> void;
              auto set(window* wnd, edwin::title title) -> void;
              auto set(window* wnd, edwin::visible visible) -> void;
              auto set(window* wnd, fn::on_window_closed cb) -> void;
              auto set(window* wnd, fn::on_window_resized cb) -> void;
              auto set(window* wnd, fn::on_window_resizing cb) -> void;
              auto set(window* wnd, fn::on_scale_changed cb) -> void;

              // How to process window messages.
              // This varies according the the stupidity of the platform.

              // macOS:
              // This is the most stupid platform. If you have an active NSApplication
              // running then you don't have to do anything, the windows you create
              // should just work. Otherwise you have to call app_beg() which will create
              // an NSApplication for you, enter the message loop and keep going until
              // app_end() is called. The frame callback you pass in will be called on
              // a timer at the given interval.
              // process_messages() is a no-op on macOS.

              // Windows:
              // This is the second most stupid platform. You can run your own message loop
              // and call process_messages() on each iteration to process window messages.
              // However this will cause your entire application to freeze while the window
              // is being resized, so to avoid this you can instead call app_beg() to have
              // edwin run a message loop for you and app_end() to stop it. The frame
              // callback you pass in will be called on a timer at the given interval.

              // Linux:
              // This is the least stupid platform. You can either run your own message loop
              // and call process_messages() on each iteration, or use app_beg()/app_end() to
              // have edwin run the loop for you. The frame callback you pass in will be
              // called at the given interval.

              // There's never any reason to mix both process_messages() and app_beg()/app_end().
              // Just do one or the other.
              auto process_messages() -> void;
              auto app_beg(edwin::fn::frame frame, edwin::frame_interval interval) -> void;
              auto app_end() -> void;

} // edwin
