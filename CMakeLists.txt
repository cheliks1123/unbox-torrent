cmake_minimum_required(VERSION 3.16)
project(Unbox LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)

# --- zlib (system one on Linux/macOS, fetched on Windows) -----------------------
find_package(ZLIB QUIET)
if(NOT ZLIB_FOUND)
  set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(zlib GIT_REPOSITORY https://github.com/madler/zlib GIT_TAG v1.3.1)
  FetchContent_MakeAvailable(zlib)
  add_library(zlib_dep INTERFACE)
  target_link_libraries(zlib_dep INTERFACE zlibstatic)
  target_include_directories(zlib_dep INTERFACE ${zlib_SOURCE_DIR} ${zlib_BINARY_DIR})
else()
  add_library(zlib_dep INTERFACE)
  target_link_libraries(zlib_dep INTERFACE ZLIB::ZLIB)
endif()

# --- embed res/ui.html into a header (avoids MSVC string-literal size limit) -----
set(UI_SRC ${CMAKE_SOURCE_DIR}/res/ui.html)
set(UI_HPP ${CMAKE_BINARY_DIR}/gen/ui_html.hpp)
add_custom_command(
  OUTPUT ${UI_HPP}
  COMMAND ${CMAKE_COMMAND} -DIN=${UI_SRC} -DOUT=${UI_HPP} -P ${CMAKE_SOURCE_DIR}/tools/embed.cmake
  DEPENDS ${UI_SRC} ${CMAKE_SOURCE_DIR}/tools/embed.cmake)

# --- webview ---------------------------------------------------------------------
if(UNBOX_STUB_WEBVIEW)            # used only for headless testing of the app logic
  add_library(webview_dep INTERFACE)
  target_include_directories(webview_dep INTERFACE ${CMAKE_SOURCE_DIR}/test/stub)
else()
  FetchContent_Declare(webview GIT_REPOSITORY https://github.com/webview/webview GIT_TAG 0.10.0)
  FetchContent_MakeAvailable(webview)
  add_library(webview_dep INTERFACE)
  target_link_libraries(webview_dep INTERFACE webview::core)
endif()

set(SRCS src/main.cpp ${UI_HPP})
if(WIN32)
  list(APPEND SRCS res/app.rc)
  add_executable(Unbox WIN32 ${SRCS})
  target_link_libraries(Unbox PRIVATE winhttp ole32 shell32 shlwapi advapi32 user32 dwmapi)
  if(MSVC)
    target_compile_options(Unbox PRIVATE /utf-8)
  else()
    target_link_options(Unbox PRIVATE -static -mwindows)
  endif()
else()
  add_executable(Unbox ${SRCS})
  find_package(Threads REQUIRED)
  target_link_libraries(Unbox PRIVATE Threads::Threads)
endif()
target_include_directories(Unbox PRIVATE src ${CMAKE_BINARY_DIR}/gen)
target_link_libraries(Unbox PRIVATE zlib_dep webview_dep)

# standalone core test (no UI)
add_executable(core_test test/core_test.cpp)
target_include_directories(core_test PRIVATE src)
target_link_libraries(core_test PRIVATE zlib_dep)
if(NOT WIN32)
  find_package(Threads REQUIRED)
  target_link_libraries(core_test PRIVATE Threads::Threads)
endif()
