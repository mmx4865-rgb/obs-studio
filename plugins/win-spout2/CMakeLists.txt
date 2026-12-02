# Spout2 plug-in 1.15.0 (https://github.com/Off-World-Live/obs-spout2-plugin, GPL-2.0) with the
# SpoutDX part of the Spout2 SDK 2.007.009 (BSD-2-Clause, deps/SPOUTSDK) built in statically.
cmake_minimum_required(VERSION 3.28...3.30)

find_package(Qt6 REQUIRED Widgets Core)

add_library(win-spout MODULE)
add_library(OBS::win-spout ALIAS win-spout)

set(_spout deps/SPOUTSDK)
target_sources(
  win-spout
  PRIVATE
    source/win-spout.h
    source/win-spout-config.h
    source/ui/win-spout-output-settings.h
    source/ui/win-spout-output-settings.ui
    source/win-spout.cpp
    source/win-spout-source.cpp
    source/win-spout-output.cpp
    source/win-spout-filter.cpp
    source/win-spout-config.cpp
    source/ui/win-spout-output-settings.cpp
    ${_spout}/SpoutDirectX/SpoutDX/SpoutDX.cpp
    ${_spout}/SpoutGL/SpoutCopy.cpp
    ${_spout}/SpoutGL/SpoutDirectX.cpp
    ${_spout}/SpoutGL/SpoutFrameCount.cpp
    ${_spout}/SpoutGL/SpoutSenderNames.cpp
    ${_spout}/SpoutGL/SpoutSharedMemory.cpp
    ${_spout}/SpoutGL/SpoutUtils.cpp
)

target_include_directories(win-spout PRIVATE source ${_spout}/SpoutDirectX/SpoutDX ${_spout}/SpoutGL)
target_compile_definitions(win-spout PRIVATE PLUGIN_VERSION="1.15.0-vox" _CRT_SECURE_NO_WARNINGS)
target_compile_options(win-spout PRIVATE /utf-8 /W3 /wd4996 /wd4244 /wd4267)

target_link_libraries(
  win-spout
  PRIVATE OBS::libobs OBS::frontend-api Qt::Core Qt::Widgets d3d11 dxgi winmm shlwapi version
)

set_target_properties_obs(
  win-spout
  PROPERTIES FOLDER plugins
             PREFIX ""
             AUTOMOC ON
             AUTOUIC ON
             AUTORCC ON
             AUTOUIC_SEARCH_PATHS source/ui
)
