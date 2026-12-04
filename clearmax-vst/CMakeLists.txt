cmake_minimum_required(VERSION 3.16)
project(ClearMax VERSION 1.0.0 LANGUAGES CXX)

# ClearMax: free brickwall limiter / maximizer, VST 2.4 compatible.
# Windows (MSVC or MinGW) builds the plugin with its GUI; other platforms
# build it without an editor (generic host controls only).

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# no Visual C++ runtime installation needed on the user's PC
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

option(CLEARMAX_BUILD_TESTS "Build the test programs" ON)

add_library(ClearMax MODULE src/clearmax_plugin.cpp src/clearmax_editor_win.cpp)
set_target_properties(ClearMax PROPERTIES PREFIX "")

if(WIN32)
  target_sources(ClearMax PRIVATE src/clearmax.def)
  target_link_libraries(ClearMax PRIVATE user32 gdi32)
  if(MINGW)
    target_link_options(ClearMax PRIVATE -static -Wl,--kill-at)
  endif()
endif()

if(MSVC)
  target_compile_options(ClearMax PRIVATE /W4 /utf-8)
  target_compile_definitions(ClearMax PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(ClearMax PRIVATE -Wall -Wextra -Wshadow)
endif()

if(CLEARMAX_BUILD_TESTS)
  add_executable(test_dsp tests/test_dsp.cpp)
  add_executable(test_host tests/test_host.cpp)
  if(WIN32)
    target_link_libraries(test_host PRIVATE user32 gdi32)
  else()
    target_link_libraries(test_host PRIVATE ${CMAKE_DL_LIBS})
  endif()
  if(MSVC)
    target_compile_options(test_dsp PRIVATE /W4)
    target_compile_options(test_host PRIVATE /W4)
    target_compile_definitions(test_host PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()

  enable_testing()
  add_test(NAME dsp COMMAND test_dsp)
  add_test(NAME host COMMAND test_host $<TARGET_FILE:ClearMax> ${CMAKE_BINARY_DIR}/editor.bmp)
endif()
