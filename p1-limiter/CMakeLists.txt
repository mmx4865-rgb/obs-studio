cmake_minimum_required(VERSION 3.16)
project(P1Limiter VERSION 1.0.0 LANGUAGES CXX)

# P1 LIMITER: free zero-latency brickwall limiter / maximizer.
#   P1Limiter       VST2 (OBS, REAPER, ...)  -> P1Limiter.dll / P1Limiter.so
#   P1LimiterVST3   VST3                     -> P1Limiter.vst3 bundle
# Editor: Windows (GDI+) and Linux (X11 + Cairo, if found). Other platforms
# build without an editor (generic host controls).

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# no Visual C++ runtime installation needed on the user's PC
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

option(P1_BUILD_TESTS "Build the test programs" ON)

set(P1_EDITOR_SOURCES "")
set(P1_EDITOR_LIBS "")
set(P1_EDITOR_DEFS "")
if(WIN32)
  set(P1_EDITOR_SOURCES src/p1_editor_win.cpp)
  set(P1_EDITOR_LIBS gdiplus user32 gdi32)
elseif(UNIX AND NOT APPLE)
  find_package(PkgConfig)
  if(PkgConfig_FOUND)
    pkg_check_modules(P1_X11 IMPORTED_TARGET cairo x11)
  endif()
  if(P1_X11_FOUND)
    set(P1_EDITOR_SOURCES src/p1_editor_x11.cpp src/p1_canvas_cairo.cpp)
    find_package(Threads REQUIRED)
    set(P1_EDITOR_LIBS PkgConfig::P1_X11 Threads::Threads)
    set(P1_EDITOR_DEFS P1_WITH_X11)
  else()
    message(WARNING "cairo/x11 not found: building without an editor")
  endif()
endif()

function(p1_plugin_target target)
  set_target_properties(${target} PROPERTIES PREFIX "")
  target_compile_definitions(${target} PRIVATE ${P1_EDITOR_DEFS})
  target_link_libraries(${target} PRIVATE ${P1_EDITOR_LIBS})
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /utf-8)
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wshadow)
  endif()
  if(MINGW)
    target_link_options(${target} PRIVATE -static)
  endif()
endfunction()

# ---- VST2 ----
add_library(P1Limiter MODULE src/p1_plugin.cpp src/p1_view.cpp ${P1_EDITOR_SOURCES})
p1_plugin_target(P1Limiter)
if(WIN32)
  target_sources(P1Limiter PRIVATE src/p1limiter.def)
  if(MINGW)
    target_link_options(P1Limiter PRIVATE -Wl,--kill-at)
  endif()
endif()

# ---- VST3 (bundle: P1Limiter.vst3/Contents/<arch>/P1Limiter.<ext>) ----
add_library(P1LimiterVST3 MODULE src/p1_vst3.cpp src/p1_view.cpp ${P1_EDITOR_SOURCES})
p1_plugin_target(P1LimiterVST3)
if(WIN32)
  set(P1_VST3_ARCH x86_64-win)
  set(P1_VST3_SUFFIX .vst3)
else()
  set(P1_VST3_ARCH x86_64-linux)
  set(P1_VST3_SUFFIX .so)
endif()
set_target_properties(P1LimiterVST3 PROPERTIES
  OUTPUT_NAME P1Limiter
  SUFFIX ${P1_VST3_SUFFIX}
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/P1Limiter.vst3/Contents/${P1_VST3_ARCH}
  # multi-config generators (Visual Studio) must not add a Release/ folder
  LIBRARY_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/P1Limiter.vst3/Contents/${P1_VST3_ARCH}
  LIBRARY_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/P1Limiter.vst3/Contents/${P1_VST3_ARCH}
  LIBRARY_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_BINARY_DIR}/P1Limiter.vst3/Contents/${P1_VST3_ARCH}
  LIBRARY_OUTPUT_DIRECTORY_MINSIZEREL ${CMAKE_BINARY_DIR}/P1Limiter.vst3/Contents/${P1_VST3_ARCH})

# ---- tests ----
if(P1_BUILD_TESTS)
  add_executable(test_dsp tests/test_dsp.cpp)
  add_executable(test_host tests/test_host.cpp)
  add_executable(test_vst3 tests/test_vst3.cpp)
  if(WIN32)
    target_link_libraries(test_host PRIVATE user32 gdi32)
  else()
    target_link_libraries(test_host PRIVATE ${CMAKE_DL_LIBS})
    target_link_libraries(test_vst3 PRIVATE ${CMAKE_DL_LIBS})
  endif()
  if(WIN32 OR P1_X11_FOUND)
    target_compile_definitions(test_vst3 PRIVATE P1_EXPECT_EDITOR)
  endif()
  if(MSVC)
    foreach(t test_dsp test_host test_vst3)
      target_compile_options(${t} PRIVATE /W4)
      target_compile_definitions(${t} PRIVATE _CRT_SECURE_NO_WARNINGS)
    endforeach()
  endif()

  enable_testing()
  add_test(NAME dsp COMMAND test_dsp)
  add_test(NAME vst2 COMMAND test_host $<TARGET_FILE:P1Limiter> ${CMAKE_BINARY_DIR}/editor.bmp)
  add_test(NAME vst3 COMMAND test_vst3 $<TARGET_FILE:P1LimiterVST3>)
endif()
