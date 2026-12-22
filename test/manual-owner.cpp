// A manual test of window ownership, for every platform. Build it with -DEDWIN_BUILD_TESTS=ON and run it from a
// terminal:
//
//   edwin-manual-owner                  A is made by this process, and B and C, which A owns, by another one.
//   edwin-manual-owner --same-process   All three are made by this process.
//
// It prints what to try, and what happens to the windows. It ends when all of the windows have been closed.

#include "edwin-ext.hpp"
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#if !defined(_WIN32)
extern char** environ;
#endif

namespace {

constexpr auto INSTRUCTIONS = R"(
A owns B and C. Things to try:

 1. Click A. B and C stay above it.
 2. Move A around, and B and C over each other. B and C can be in either order.
 3. Put another application's window over them. It can cover all three.
    (macOS: B and C are hidden while the other application is active, unless --same-process was used.)
 4. Click A again. A comes to the front, with B and C above it.
 5. Minimise A. B and C disappear. Restore it. They come back.
 6. Look at the taskbar (Windows, Linux.) Only A has a button.
 7. Close B, then minimise and restore A. B doesn't come back.
 8. Suspend one of the processes (their IDs are below.) The other one's windows still work.
    (Windows: Resource Monitor. Linux, macOS: kill -STOP, then kill -CONT.)
 9. Close A (or kill its process.) C stays, and its title says that its owner is gone.

)";

struct test_window {
	std::string name;
	edwin::window* wnd = nullptr;
};

std::vector<test_window> windows;

auto log(std::string_view name, const char* what) -> void {
	std::printf("%.*s: %s\n", int(name.size()), name.data(), what);
	std::fflush(stdout);
}

auto make_window(std::string name, edwin::position position, edwin::size size, edwin::owner owner) -> edwin::window* {
	const auto title = name + (owner.window ? " (owned by A)" : " (the owner)");
	edwin::window_config cfg;
	cfg.owner     = owner;
	cfg.position  = position;
	cfg.resizable = {true};
	cfg.size      = size;
	cfg.title     = {title};
	cfg.visible   = edwin::show;
	cfg.on_closed.fn = [name] {
		log(name, "closed");
		for (auto& w : windows) {
			if (w.name == name) {
				edwin::destroy(std::exchange(w.wnd, nullptr));
			}
		}
		for (const auto& w : windows) {
			if (w.wnd) {
				return;
			}
		}
		edwin::app_end();
	};
	cfg.on_owner_gone.fn = [name] {
		log(name, "the owner is gone");
		for (const auto& w : windows) {
			if (w.name == name && w.wnd) {
				edwin::set(w.wnd, edwin::title{name + " (owner gone)"});
			}
		}
	};
	const auto wnd = edwin::create(cfg);
	if (!wnd) {
		std::fprintf(stderr, "Failed to create window %s\n", name.c_str());
		std::exit(EXIT_FAILURE);
	}
	windows.push_back({name, wnd});
	return wnd;
}

auto make_owned_windows(edwin::owner owner) -> void {
	make_window("B", {200, 200}, {300, 200}, owner);
	make_window("C", {350, 300}, {300, 200}, owner);
}

auto run() -> void {
	edwin::app_beg({}, {std::chrono::milliseconds{10}});
}

#if defined(_WIN32) ////////////////////////////////////////////////////////

using process = HANDLE;

auto get_process_id() -> unsigned long {
	return GetCurrentProcessId();
}

auto start_other_process(const std::string& window, const std::string& owner_process) -> process {
	auto path = std::wstring(32768, L'\0');
	path.resize(GetModuleFileNameW(nullptr, path.data(), DWORD(path.size())));
	auto command_line = L"\"" + path + L"\" --owner " + std::wstring{window.begin(), window.end()} + L" " + std::wstring{owner_process.begin(), owner_process.end()};
	auto startup = STARTUPINFOW{};
	startup.cb = sizeof(startup);
	auto info = PROCESS_INFORMATION{};
	if (!CreateProcessW(path.c_str(), command_line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &info)) {
		return nullptr;
	}
	CloseHandle(info.hThread);
	return info.hProcess;
}

auto wait_for(process p) -> void {
	WaitForSingleObject(p, INFINITE);
	CloseHandle(p);
}

#else //////////////////////////////////////////////////////////////////////

using process = pid_t;

auto get_process_id() -> unsigned long {
	return (unsigned long)(getpid());
}

auto get_exe_path() -> std::string {
#if defined(__APPLE__)
	auto size = std::uint32_t{0};
	_NSGetExecutablePath(nullptr, &size);
	auto out = std::string(size, '\0');
	_NSGetExecutablePath(out.data(), &size);
	return out.c_str();
#else
	return "/proc/self/exe";
#endif
}

auto start_other_process(std::string window, std::string owner_process) -> process {
	auto path = get_exe_path();
	auto flag = std::string{"--owner"};
	char* const argv[] = {path.data(), flag.data(), window.data(), owner_process.data(), nullptr};
	auto out = process{0};
	return posix_spawn(&out, path.c_str(), nullptr, nullptr, argv, environ) == 0 ? out : 0;
}

auto wait_for(process p) -> void {
	waitpid(p, nullptr, 0);
}

#endif /////////////////////////////////////////////////////////////////////

} // namespace

auto main(int argc, const char* argv[]) -> int {
	const auto mode = argc > 1 ? std::string_view{argv[1]} : std::string_view{};
	if (mode == "--owner" && argc > 3) {
#if defined(__APPLE__)
		// So that the process with B and C has no Dock icon.
		[[NSApplication sharedApplication] setActivationPolicy: NSApplicationActivationPolicyAccessory];
#endif
		std::printf("Process with B and C: %lu\n", get_process_id());
		std::fflush(stdout);
		make_owned_windows({std::strtoull(argv[2], nullptr, 10), std::strtoull(argv[3], nullptr, 10)});
		run();
		return EXIT_SUCCESS;
	}
	if (!mode.empty() && mode != "--same-process") {
		std::fprintf(stderr, "Usage: %s [--same-process]\n", argv[0]);
		return EXIT_FAILURE;
	}
	std::printf("%sProcess with A: %lu\n", INSTRUCTIONS, get_process_id());
	std::fflush(stdout);
	const auto owner = edwin::make_owner(*make_window("A", {100, 100}, {700, 500}, {}));
	if (mode == "--same-process") {
		make_owned_windows(owner);
		run();
		return EXIT_SUCCESS;
	}
	const auto other = start_other_process(std::to_string(owner.window), std::to_string(owner.process));
	if (!other) {
		std::fprintf(stderr, "Failed to start the other process\n");
		return EXIT_FAILURE;
	}
	run();
	wait_for(other);
	return EXIT_SUCCESS;
}
