cmake_minimum_required(VERSION 3.20)
project(edwin)
if (UNIX AND NOT APPLE)
	set(LINUX TRUE)
endif()
add_library(edwin STATIC ${edwin_src})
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
	$<$<BOOL:${WIN32}>:dwmapi>
	$<$<BOOL:${LINUX}>:X11::X11>
)
if (APPLE)
	target_link_libraries(edwin PUBLIC
		"-framework Cocoa"
	)
endif()
set_target_properties(edwin PROPERTIES CXX_STANDARD 20)
option(EDWIN_BUILD_TESTS "Build edwin's tests" OFF)
if (EDWIN_BUILD_TESTS AND LINUX)
	enable_testing()
	add_executable(edwin-test test/test-lin.cpp)
	target_link_libraries(edwin-test PRIVATE edwin::edwin)
	set_target_properties(edwin-test PROPERTIES CXX_STANDARD 20)
	add_test(NAME no-display COMMAND edwin-test no-display)
	add_test(NAME unreachable-display COMMAND edwin-test unreachable-display)
	# This one needs an X server, so it's only run if xvfb-run (which starts one) is available.
	find_program(EDWIN_XVFB_RUN xvfb-run)
	if (EDWIN_XVFB_RUN)
		add_test(NAME display-comes-back COMMAND ${EDWIN_XVFB_RUN} -a $<TARGET_FILE:edwin-test> display-comes-back)
		add_test(NAME scale-at-start COMMAND ${EDWIN_XVFB_RUN} -a $<TARGET_FILE:edwin-test> scale-at-start)
		add_test(NAME scale-changes COMMAND ${EDWIN_XVFB_RUN} -a $<TARGET_FILE:edwin-test> scale-changes)
	endif()
endif()
if (EDWIN_BUILD_TESTS AND WIN32)
	enable_testing()
	add_executable(edwin-test test/test-win.cpp)
	target_link_libraries(edwin-test PRIVATE edwin::edwin)
	set_target_properties(edwin-test PROPERTIES CXX_STANDARD 20)
	add_test(NAME scale-unaware COMMAND edwin-test scale-unaware)
	add_test(NAME scale-aware COMMAND edwin-test scale-aware)
	add_test(NAME dpi-changed COMMAND edwin-test dpi-changed)
	add_test(NAME resizable COMMAND edwin-test resizable)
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