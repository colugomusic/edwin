cmake_minimum_required(VERSION 3.23)
project(edwin LANGUAGES CXX)
if (UNIX AND NOT APPLE)
	set(LINUX TRUE)
endif()
if (APPLE)
	enable_language(OBJCXX)
	set_source_files_properties(src/edwin-mac.mm PROPERTIES COMPILE_OPTIONS "-fno-objc-arc")
endif()
add_library(edwin STATIC)
add_library(edwin::edwin ALIAS edwin)
target_sources(edwin PRIVATE
	$<$<BOOL:${APPLE}>:src/edwin-mac.mm>
	$<$<BOOL:${LINUX}>:src/edwin-lin.cpp>
	$<$<BOOL:${WIN32}>:src/edwin-win.cpp>
)
target_sources(edwin PUBLIC
	FILE_SET HEADERS
	BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/include
	FILES
		${CMAKE_CURRENT_SOURCE_DIR}/include/edwin.hpp
		${CMAKE_CURRENT_SOURCE_DIR}/include/edwin-ext.hpp
		${CMAKE_CURRENT_SOURCE_DIR}/include/edwin-object.hpp
)
if (LINUX)
	find_package(X11 REQUIRED)
endif()
target_link_libraries(edwin PUBLIC
	$<$<BOOL:${LINUX}>:X11::X11>
)
if (APPLE)
	target_link_libraries(edwin PUBLIC
		"-framework Cocoa"
	)
endif()
# (The headers need C++20 too. The library is likely to end up in a shared one, e.g. a plugin.)
target_compile_features(edwin PUBLIC cxx_std_20)
set_target_properties(edwin PROPERTIES POSITION_INDEPENDENT_CODE ON)
option(EDWIN_BUILD_TESTS "Build edwin's tests" OFF)
if (EDWIN_BUILD_TESTS AND LINUX)
	enable_testing()
	add_executable(edwin-test test/test-lin.cpp)
	target_link_libraries(edwin-test PRIVATE edwin::edwin)
	add_test(NAME no-display COMMAND edwin-test no-display)
	add_test(NAME unreachable-display COMMAND edwin-test unreachable-display)
	# This one needs an X server, so it's only run if xvfb-run (which starts one) is available.
	find_program(EDWIN_XVFB_RUN xvfb-run)
	if (EDWIN_XVFB_RUN)
		add_test(NAME display-comes-back COMMAND ${EDWIN_XVFB_RUN} -a $<TARGET_FILE:edwin-test> display-comes-back)
		add_test(NAME scale-at-start COMMAND ${EDWIN_XVFB_RUN} -a $<TARGET_FILE:edwin-test> scale-at-start)
		add_test(NAME scale-changes COMMAND ${EDWIN_XVFB_RUN} -a $<TARGET_FILE:edwin-test> scale-changes)
		foreach (test properties resize close owner-hints owner-gone)
			add_test(NAME ${test} COMMAND ${EDWIN_XVFB_RUN} -a $<TARGET_FILE:edwin-test> ${test})
		endforeach()
		# What an owned window does is mostly up to the window manager. This is run with each of these which is installed.
		# (xfwm4 needs a D-Bus session.)
		find_program(EDWIN_DBUS_RUN_SESSION dbus-run-session)
		if (EDWIN_DBUS_RUN_SESSION)
			set(edwin_xfwm4_launcher ${EDWIN_DBUS_RUN_SESSION} --)
		endif()
		foreach (wm openbox xfwm4)
			find_program(EDWIN_WM_${wm} ${wm})
			if (EDWIN_WM_${wm})
				add_test(NAME owner-${wm} COMMAND ${EDWIN_XVFB_RUN} -a ${edwin_${wm}_launcher} $<TARGET_FILE:edwin-test> owner-wm ${EDWIN_WM_${wm}})
			endif()
		endforeach()
	endif()
endif()
if (EDWIN_BUILD_TESTS AND WIN32)
	enable_testing()
	add_executable(edwin-test test/test-win.cpp)
	target_link_libraries(edwin-test PRIVATE edwin::edwin)
	add_test(NAME scale-unaware COMMAND edwin-test scale-unaware)
	add_test(NAME scale-aware COMMAND edwin-test scale-aware)
	add_test(NAME dpi-changed COMMAND edwin-test dpi-changed)
	add_test(NAME resizable COMMAND edwin-test resizable)
	foreach (test properties close owner-same-thread owner-process owner-hung-owner owner-hung-owned)
		add_test(NAME ${test} COMMAND edwin-test ${test})
	endforeach()
endif()
# This isn't run by ctest. See the comment at the top of it.
if (EDWIN_BUILD_TESTS)
	add_executable(edwin-manual-owner test/manual-owner.cpp)
	target_link_libraries(edwin-manual-owner PRIVATE edwin::edwin)
	if (APPLE)
		set_source_files_properties(test/manual-owner.cpp PROPERTIES LANGUAGE OBJCXX)
	endif()
endif()
include(CMakePackageConfigHelpers)
install(TARGETS edwin EXPORT edwin-targets FILE_SET HEADERS DESTINATION include/edwin)
install(EXPORT edwin-targets FILE edwin-targets.cmake NAMESPACE edwin:: DESTINATION lib/cmake/edwin)
configure_package_config_file(
    "${CMAKE_CURRENT_LIST_DIR}/cmake/edwin-config.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/edwin-config.cmake"
    INSTALL_DESTINATION lib/cmake/edwin
)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/edwin-config.cmake" DESTINATION lib/cmake/edwin)
