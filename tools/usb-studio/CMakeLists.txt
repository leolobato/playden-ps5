# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.22)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
# The oldest macOS the shipped app opens on: the minimum the bundled Qt 6.9 frameworks are
# built for. Without a target the compiler stamps the SDK's version on the binary, and the app
# refuses to open on anything older. check-macos-target.sh reads this line.
set(STUDIO_MACOS_TARGET 12.0)
# A build folder configured before this kept an empty target in its cache: replace it.
if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET ${STUDIO_MACOS_TARGET} CACHE STRING "Minimum macOS version" FORCE)
endif()
project(PlaydenUSBStudio VERSION 2.1 LANGUAGES C CXX)
if(APPLE AND CMAKE_OSX_DEPLOYMENT_TARGET VERSION_GREATER STUDIO_MACOS_TARGET)
    message(FATAL_ERROR "CMAKE_OSX_DEPLOYMENT_TARGET ${CMAKE_OSX_DEPLOYMENT_TARGET} is newer than "
        "macOS ${STUDIO_MACOS_TARGET}, the oldest version USB Studio supports")
endif()
set(CMAKE_CXX_STANDARD 17)
# Qt 6.9 still asks the linker for AGL on SDKs where it has been removed.
if(APPLE AND CMAKE_OSX_SYSROOT AND NOT EXISTS "${CMAKE_OSX_SYSROOT}/System/Library/Frameworks/AGL.framework")
    set(WrapOpenGL_AGL "-framework OpenGL")
endif()
find_package(Qt6 6.4 REQUIRED COMPONENTS Widgets)
include(FetchContent)
set(BUILD_SHARED_LIBS OFF)
set(HIDAPI_WITH_LIBUSB OFF)
set(HIDAPI_INSTALL_TARGETS OFF)
set(HIDAPI_BUILD_HIDTEST OFF)
FetchContent_Declare(hidapi
 URL https://codeload.github.com/libusb/hidapi/tar.gz/refs/tags/hidapi-0.15.0
 URL_HASH SHA256=5d84dec684c27b97b921d2f3b73218cb773cf4ea915caee317ac8fc73cef8136)
FetchContent_MakeAvailable(hidapi)
add_library(studio_data STATIC desktop/package.cpp desktop/controls.cpp)
target_link_libraries(studio_data PUBLIC Qt6::Core)
target_include_directories(studio_data PUBLIC desktop)
add_executable(PlaydenUSBStudio WIN32 MACOSX_BUNDLE desktop/studio.cpp desktop/panel.cpp)
target_link_libraries(PlaydenUSBStudio PRIVATE studio_data Qt6::Widgets hidapi::hidapi)
if(MINGW)
    set_property(TARGET PlaydenUSBStudio PROPERTY qt_no_entrypoint TRUE)
endif()
set_target_properties(PlaydenUSBStudio PROPERTIES MACOSX_BUNDLE_GUI_IDENTIFIER dev.playden.usbstudio
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/desktop/Info.plist.in")
include(CTest)
if(BUILD_TESTING)
 add_executable(package_test desktop/test.cpp)
 target_link_libraries(package_test PRIVATE studio_data hidapi::include)
 target_compile_definitions(package_test PRIVATE
    STUDIO_TESTDATA="${CMAKE_CURRENT_SOURCE_DIR}/desktop/testdata")
 add_test(NAME package COMMAND package_test)
 set(STUDIO_RADIO_PACKAGE "" CACHE FILEPATH "Optional 415-report HID Lab Radio package")
 if(STUDIO_RADIO_PACKAGE)
    add_test(NAME radio_package COMMAND package_test "${STUDIO_RADIO_PACKAGE}")
 endif()
 add_test(NAME launch COMMAND PlaydenUSBStudio --smoke-test)
 set_tests_properties(launch PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)
 if(APPLE)
    add_test(NAME macos_target COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/check-macos-target.sh"
        "$<TARGET_BUNDLE_DIR:PlaydenUSBStudio>")
 endif()
endif()
