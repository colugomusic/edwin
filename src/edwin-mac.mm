#include "edwin-ext.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <memory>
#include <optional>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

#if __has_feature(objc_arc)
#error "This file has to be compiled without ARC (-fno-objc-arc)."
#endif

// Tells the window what happens to its NSWindow.
@interface EdwinWindowDelegate : NSObject <NSWindowDelegate>
@property (nonatomic, readwrite) edwin::window* wnd; // Null once the window has been destroyed.
@end

// Calls a function every so often, until it's invalidated.
@interface EdwinTimerTarget : NSObject
@property (nonatomic) std::function<void()> fn;
- (void) fire: (NSTimer*) timer;
@end

namespace edwin {

static constexpr auto MIN_SIZE = 10;

// While a window has an owner, this is how often it checks up on the owner, in seconds. (macOS doesn't say when another
// application's window is minimised or closed.)
static constexpr auto OWNER_TIMER_INTERVAL = 0.25;

struct window {
	NSWindow* nswindow            = nil;
	NSView* nsview                = nil;
	EdwinWindowDelegate* delegate = nil;
	bool want_visible             = false; // It's only actually visible if its owner isn't hiding it, too.
	bool owner_hidden             = false;
	bool owner_gone_pending       = false; // The owner turned out not to exist when it was set. on_owner_gone is still to be called.
	edwin::owner owner;                    // No process if there's no owner.
	NSWindow* local_owner         = nil;   // The owner, if it's in this process. (Retained.)
	NSTimer* owner_timer          = nil;
	id activation_observer        = nil;
	id owner_close_observer       = nil;
	fn::on_window_closed on_closed;
	fn::on_window_resized on_resized;
	fn::on_window_resizing on_resizing;
	fn::on_scale_changed on_scale_changed;
	fn::on_owner_gone on_owner_gone;
};

static std::vector<window*> windows_;
static NSTimer* app_timer_ = nil;

// Calls a window's callback, if there is one. (A copy of it, because it may replace itself or destroy the window.)
template <typename Fn, typename... Args> static
auto call(const Fn& callback, Args... args) -> void {
	if (const auto copy = callback; copy.fn) {
		copy.fn(args...);
	}
}

static
auto get_content_size(const window& wnd) -> edwin::size {
	const auto rect = [wnd.nswindow contentRectForFrameRect: [wnd.nswindow frame]];
	return {int(rect.size.width), int(rect.size.height)};
}

} // edwin

@implementation EdwinWindowDelegate
- (BOOL) windowShouldClose: (id) sender {
	// The window isn't closed, only hidden. It's up to the user to destroy it.
	if (const auto wnd = self.wnd) {
		edwin::set(wnd, edwin::hide);
		edwin::call(wnd->on_closed);
	}
	return NO;
}
- (void) windowDidResize: (NSNotification*) notification {
	if (const auto wnd = self.wnd) {
		const auto size = edwin::get_content_size(*wnd);
		if ([wnd->nswindow inLiveResize]) { edwin::call(wnd->on_resizing, size); }
		else                              { edwin::call(wnd->on_resized, size); }
	}
}
- (void) windowDidEndLiveResize: (NSNotification*) notification {
	if (const auto wnd = self.wnd) {
		edwin::call(wnd->on_resized, edwin::get_content_size(*wnd));
	}
}
- (void) windowDidChangeBackingProperties: (NSNotification*) notification {
	// (The colour space may be all that changed.)
	const auto old_scale = [[[notification userInfo] objectForKey: NSBackingPropertyOldScaleFactorKey] doubleValue];
	if (const auto wnd = self.wnd; wnd && [wnd->nswindow backingScaleFactor] != old_scale) {
		edwin::call(wnd->on_scale_changed, edwin::get_scale(*wnd));
	}
}
@end

@implementation EdwinTimerTarget
- (void) fire: (NSTimer*) timer {
	// (A copy, because it may invalidate the timer, which releases this.)
	if (const auto copy = self.fn) {
		copy();
	}
}
@end

namespace edwin {

// (Retained. It has to be invalidated and released.) It also runs while a menu is open or a window is being resized.
static
auto make_timer(double interval, std::function<void()> fn) -> NSTimer* {
	const auto target = [[EdwinTimerTarget alloc] init];
	target.fn = std::move(fn);
	const auto timer = [[NSTimer timerWithTimeInterval: interval target: target selector: @selector(fire:) userInfo: nil repeats: YES] retain];
	[target release]; // The timer retains it.
	[[NSRunLoop mainRunLoop] addTimer: timer forMode: NSRunLoopCommonModes];
	return timer;
}

static
auto stop_timer(NSTimer** timer) -> void {
	if (const auto t = std::exchange(*timer, nullptr)) {
		[t invalidate];
		[t release];
	}
}

static
auto is_alive(window* wnd) -> bool {
	return std::find(windows_.begin(), windows_.end(), wnd) != windows_.end();
}

// OWNERS //////////////////////////////////////////////////////////////////////////////////////////////////////////////

// What the window server says about a window of any process.
struct window_info {
	std::uint64_t process = 0;
	bool on_screen        = false;
};

static
auto get_window_info(std::uint64_t window_number) -> std::optional<window_info> {
	const auto list = CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, CGWindowID(window_number));
	if (!list) {
		return std::nullopt;
	}
	auto out = std::optional<window_info>{};
	for (NSDictionary* info in (NSArray*)(list)) {
		if ([[info objectForKey: (NSString*)(kCGWindowNumber)] unsignedLongLongValue] == window_number) {
			out = window_info{
				[[info objectForKey: (NSString*)(kCGWindowOwnerPID)] unsignedLongLongValue],
				bool([[info objectForKey: (NSString*)(kCGWindowIsOnscreen)] boolValue]),
			};
		}
	}
	CFRelease(list);
	return out;
}

static
auto process_exists(std::uint64_t process) -> bool {
	return kill(pid_t(process), 0) == 0 || errno != ESRCH;
}

static
auto has_owner(const window& wnd) -> bool {
	return wnd.owner.process != 0;
}

static
auto owner_exists(const window& wnd) -> bool {
	if (wnd.local_owner)  { return true; } // (We're told when it closes.)
	if (wnd.owner.window) { return get_window_info(wnd.owner.window).has_value(); }
	return process_exists(wnd.owner.process);
}

static
auto is_hidden_by_owner(const window& wnd) -> bool {
	if (!has_owner(wnd)) {
		return false;
	}
	if (wnd.local_owner) {
		return ![wnd.local_owner isVisible]; // It isn't when it's minimised.
	}
	// The window floats above every other application's windows, so it can only be there while it belongs in front.
	const auto active = std::uint64_t([[[NSWorkspace sharedWorkspace] frontmostApplication] processIdentifier]);
	if (active != wnd.owner.process && active != std::uint64_t(getpid())) {
		return true;
	}
	if (wnd.owner.window) {
		const auto info = get_window_info(wnd.owner.window);
		return info && !info->on_screen;
	}
	return false;
}

static
auto apply_visibility(window* wnd, bool bring_to_front = false) -> void {
	const auto visible = wnd->want_visible && !wnd->owner_hidden;
	if (visible) {
		if (wnd->local_owner && [wnd->nswindow parentWindow] != wnd->local_owner) {
			// (Adding a child window also shows it, so it's only done when it should be visible.)
			[wnd->local_owner addChildWindow: wnd->nswindow ordered: NSWindowAbove];
		}
		if (bring_to_front || ![wnd->nswindow isVisible]) {
			if (has_owner(*wnd)) { [wnd->nswindow orderFrontRegardless]; } // This process may not be the active one.
			else                 { [wnd->nswindow makeKeyAndOrderFront: nil]; }
		}
	}
	else {
		if (const auto parent = [wnd->nswindow parentWindow]) {
			[parent removeChildWindow: wnd->nswindow];
		}
		// (Even if it isn't visible: it may be minimised.)
		[wnd->nswindow orderOut: nil];
	}
}

// Makes it an independent window (which is shown, if it was only hidden because of its owner.)
static
auto unlink_owner(window* wnd) -> void {
	stop_timer(&wnd->owner_timer);
	if (const id observer = std::exchange(wnd->activation_observer, nullptr)) {
		[[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver: observer];
		[observer release];
	}
	if (const id observer = std::exchange(wnd->owner_close_observer, nullptr)) {
		[[NSNotificationCenter defaultCenter] removeObserver: observer];
		[observer release];
	}
	if (const auto parent = [wnd->nswindow parentWindow]) {
		[parent removeChildWindow: wnd->nswindow];
	}
	[std::exchange(wnd->local_owner, nullptr) release];
	wnd->owner        = {};
	wnd->owner_hidden = false;
	[wnd->nswindow setLevel: NSNormalWindowLevel];
	[wnd->nswindow setCollectionBehavior: [wnd->nswindow collectionBehavior] & ~NSWindowCollectionBehaviorFullScreenAuxiliary];
	[wnd->nswindow setStyleMask: [wnd->nswindow styleMask] | NSWindowStyleMaskMiniaturizable];
}

static
auto lose_owner(window* wnd) -> void {
	unlink_owner(wnd);
	apply_visibility(wnd);
	call(wnd->on_owner_gone);
}

// Makes sure that the window is where it should be with respect to its owner, and that there still is one.
static
auto follow_owner(window* wnd) -> void {
	if (std::exchange(wnd->owner_gone_pending, false)) {
		stop_timer(&wnd->owner_timer);
		call(wnd->on_owner_gone);
		return;
	}
	if (!has_owner(*wnd)) {
		return;
	}
	if (!owner_exists(*wnd)) {
		lose_owner(wnd);
		return;
	}
	const auto was_hidden = std::exchange(wnd->owner_hidden, is_hidden_by_owner(*wnd));
	if (was_hidden != wnd->owner_hidden) {
		apply_visibility(wnd);
	}
}

static
auto link_owner(window* wnd, edwin::owner owner, NSWindow* local_owner) -> void {
	wnd->owner       = owner;
	wnd->local_owner = [local_owner retain];
	// A window which belongs to another one has no good place to be minimised to.
	[wnd->nswindow setStyleMask: [wnd->nswindow styleMask] & ~NSWindowStyleMaskMiniaturizable];
	// (So that it can be seen when the owner is full-screen.)
	[wnd->nswindow setCollectionBehavior: [wnd->nswindow collectionBehavior] | NSWindowCollectionBehaviorFullScreenAuxiliary];
	if (local_owner) {
		wnd->owner_close_observer = [[[NSNotificationCenter defaultCenter]
			addObserverForName: NSWindowWillCloseNotification
			object:             local_owner
			queue:              nil
			usingBlock:         ^(NSNotification*) {
				if (is_alive(wnd)) {
					// on_owner_gone is called from the timer, not in the middle of the owner being closed.
					unlink_owner(wnd);
					apply_visibility(wnd);
					wnd->owner_gone_pending = true;
					wnd->owner_timer = make_timer(0.0, [wnd] { follow_owner(wnd); });
				}
			}
		] retain];
	}
	else {
		[wnd->nswindow setLevel: NSFloatingWindowLevel];
		wnd->activation_observer = [[[[NSWorkspace sharedWorkspace] notificationCenter]
			addObserverForName: NSWorkspaceDidActivateApplicationNotification
			object:             nil
			queue:              nil
			usingBlock:         ^(NSNotification*) {
				if (is_alive(wnd)) {
					follow_owner(wnd);
				}
			}
		] retain];
	}
	wnd->owner_timer  = make_timer(OWNER_TIMER_INTERVAL, [wnd] { follow_owner(wnd); });
	wnd->owner_hidden = is_hidden_by_owner(*wnd);
}

// Would the window end up being its own owner?
static
auto is_owned_by(NSWindow* nswindow, NSWindow* owner) -> bool {
	for (auto i = 0; nswindow && i < 100; i++) {
		if (nswindow == owner) {
			return true;
		}
		const auto pos = std::find_if(windows_.begin(), windows_.end(), [nswindow](const window* w) { return w->nswindow == nswindow; });
		nswindow = pos != windows_.end() ? (*pos)->local_owner : [nswindow parentWindow];
	}
	return false;
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

static
auto clamp(edwin::size size) -> NSSize {
	return NSMakeSize(std::max(MIN_SIZE, size.width), std::max(MIN_SIZE, size.height));
}

// Our positions are of the top left corner, and go down from the top of the primary display. Cocoa's are of the bottom
// left corner, and go up from the bottom of it.
static
auto to_cocoa_origin(edwin::position position, double frame_height) -> NSPoint {
	const auto screens = [NSScreen screens];
	const auto top     = [screens count] > 0 ? NSMaxY([[screens objectAtIndex: 0] frame]) : 0.0;
	return NSMakePoint(position.x, top - position.y - frame_height);
}

auto create(window_config cfg) -> window* {
	// (There can't be any windows without one.)
	[NSApplication sharedApplication];
	auto wnd = std::make_unique<window>();
	const auto size = clamp(cfg.size);
	const auto rect = NSMakeRect(0, 0, size.width, size.height);
	auto style = NSWindowStyleMask(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable);
	if (cfg.resizable.value) {
		style |= NSWindowStyleMaskResizable;
	}
	wnd->nswindow = [[NSWindow alloc]
		initWithContentRect: rect
		styleMask:           style
		backing:             NSBackingStoreBuffered
		defer:               NO
	];
	if (!wnd->nswindow) {
		return nullptr;
	}
	// destroy() releases it.
	[wnd->nswindow setReleasedWhenClosed: NO];
	wnd->nsview = [[NSView alloc] initWithFrame: rect];
	[wnd->nswindow setContentView: wnd->nsview];
	wnd->delegate     = [[EdwinWindowDelegate alloc] init];
	wnd->delegate.wnd = wnd.get();
	[wnd->nswindow setDelegate: wnd->delegate];
	windows_.push_back(wnd.get());
	set(wnd.get(), cfg.position);
	set(wnd.get(), cfg.title);
	set(wnd.get(), std::move(cfg.on_closed));
	set(wnd.get(), std::move(cfg.on_resized));
	set(wnd.get(), std::move(cfg.on_resizing));
	set(wnd.get(), std::move(cfg.on_scale_changed));
	set(wnd.get(), std::move(cfg.on_owner_gone));
	set(wnd.get(), cfg.owner);
	set(wnd.get(), cfg.visible);
	return wnd.release();
}

auto destroy(window* wnd) -> void {
	if (!wnd) { return; }
	unlink_owner(wnd);
	std::erase(windows_, wnd);
	wnd->delegate.wnd = nullptr;
	[wnd->nswindow setDelegate: nil];
	[wnd->nswindow close];
	// (Not released straight away, because this may have been called from one of their methods.)
	[wnd->nswindow autorelease];
	[wnd->delegate autorelease];
	[wnd->nsview autorelease];
	delete wnd;
}

auto get_native_handle(const window& wnd) -> native_handle {
	return {wnd.nsview};
}

auto get_nsview(const window& wnd) -> NSView* {
	return wnd.nsview;
}

auto get_nswindow(const window& wnd) -> NSWindow* {
	return wnd.nswindow;
}

auto make_owner(NSWindow* nswindow) -> owner {
	// (A window which hasn't been given a number yet has one which isn't positive.)
	const auto number = [nswindow windowNumber];
	return {number > 0 ? std::uint64_t(number) : 0, std::uint64_t(getpid())};
}

auto make_owner(const window& wnd) -> owner {
	return make_owner(wnd.nswindow);
}

auto get_scale(const window& wnd) -> scale {
	return {float([wnd.nswindow backingScaleFactor])};
}

auto set(window*, edwin::icon) -> void {
	// No-op on macOS.
}

auto set(window* wnd, edwin::owner owner) -> void {
	wnd->owner_gone_pending = false;
	unlink_owner(wnd);
	NSWindow* local_owner = nil;
	auto gone = false;
	if (owner.window) {
		if (const auto info = get_window_info(owner.window)) {
			owner.process = info->process;
			if (owner.process == std::uint64_t(getpid())) {
				local_owner = [NSApp windowWithWindowNumber: NSInteger(owner.window)];
			}
		}
		else {
			gone = true;
		}
	}
	else if (owner.process) {
		gone = !process_exists(owner.process);
	}
	if (gone) {
		wnd->owner_gone_pending = true;
		wnd->owner_timer = make_timer(0.0, [wnd] { follow_owner(wnd); });
	}
	else if (owner.process && !is_owned_by(local_owner, wnd->nswindow)) {
		link_owner(wnd, owner, local_owner);
	}
	apply_visibility(wnd);
}

auto set(window* wnd, edwin::position position) -> void {
	const auto frame = [wnd->nswindow frame];
	[wnd->nswindow setFrameOrigin: to_cocoa_origin(position, frame.size.height)];
}

auto set(window* wnd, edwin::position position, edwin::size size) -> void {
	const auto content = clamp(size);
	auto frame = [wnd->nswindow frameRectForContentRect: NSMakeRect(0, 0, content.width, content.height)];
	frame.origin = to_cocoa_origin(position, frame.size.height);
	[wnd->nswindow setFrame: frame display: YES];
}

auto set(window* wnd, edwin::resizable resizable) -> void {
	const auto mask = [wnd->nswindow styleMask];
	if (resizable.value) {
		[wnd->nswindow setStyleMask: mask | NSWindowStyleMaskResizable];
	} else {
		[wnd->nswindow setStyleMask: mask & ~NSWindowStyleMaskResizable];
	}
}

auto set(window* wnd, edwin::size size) -> void {
	const auto content = clamp(size);
	const auto old_frame = [wnd->nswindow frame];
	auto frame = [wnd->nswindow frameRectForContentRect: NSMakeRect(0, 0, content.width, content.height)];
	// The top left corner stays where it is.
	frame.origin.x = old_frame.origin.x;
	frame.origin.y = NSMaxY(old_frame) - frame.size.height;
	[wnd->nswindow setFrame: frame display: YES];
}

auto set(window* wnd, edwin::title title) -> void {
	// (It's nil if the text isn't valid UTF-8.)
	const auto text = [[NSString alloc] initWithBytes: title.value.data() length: title.value.size() encoding: NSUTF8StringEncoding];
	[wnd->nswindow setTitle: text ? text : @""];
	[text release];
}

auto set(window* wnd, edwin::visible visible) -> void {
	wnd->want_visible = visible.value;
	wnd->owner_hidden = is_hidden_by_owner(*wnd);
	apply_visibility(wnd, true);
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
	// No-op on macOS.
}

auto app_beg(edwin::fn::frame frame, edwin::frame_interval interval) -> void {
	@autoreleasepool {
		const auto app = [NSApplication sharedApplication];
		// This is what a process which isn't an application bundle has to begin with: it can't have windows which can be
		// activated. (Any other policy was chosen by somebody, so it's left alone.)
		if ([app activationPolicy] == NSApplicationActivationPolicyProhibited) {
			[app setActivationPolicy: NSApplicationActivationPolicyRegular];
		}
		stop_timer(&app_timer_);
		app_timer_ = make_timer(std::chrono::duration<double>(interval.value).count(), std::move(frame.fn));
		[app run];
		stop_timer(&app_timer_);
	}
}

auto app_end() -> void {
	stop_timer(&app_timer_);
	[NSApp stop: nil];
	// The loop only notices that it's been stopped after it has handled an event.
	const auto event = [NSEvent
		otherEventWithType: NSEventTypeApplicationDefined
		location:           NSMakePoint(0, 0)
		modifierFlags:      0
		timestamp:          0
		windowNumber:       0
		context:            nil
		subtype:            0
		data1:              0
		data2:              0
	];
	[NSApp postEvent: event atStart: YES];
}

} // edwin
