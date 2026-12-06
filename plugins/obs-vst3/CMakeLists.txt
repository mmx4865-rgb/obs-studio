cmake_minimum_required(VERSION 3.28...3.30)

option(ENABLE_VST3 "Enable building OBS with the VST 3 plugin host filter" ON)

if(NOT ENABLE_VST3)
  target_disable(obs-vst3)
  return()
endif()

set(VST3_SDK_ROOT "${CMAKE_SOURCE_DIR}/deps/vst3sdk")
if(NOT EXISTS "${VST3_SDK_ROOT}/pluginterfaces/base/funknown.h")
  message(FATAL_ERROR "VST3 SDK submodules missing - run: git submodule update --init deps/vst3sdk")
endif()

# --- Minimal VST3 SDK hosting library (MIT licensed, vendored as submodules) ---
add_library(obs-vst3-sdk STATIC)
target_sources(
  obs-vst3-sdk
  PRIVATE
    ${VST3_SDK_ROOT}/base/source/baseiids.cpp
    ${VST3_SDK_ROOT}/base/source/fbuffer.cpp
    ${VST3_SDK_ROOT}/base/source/fdebug.cpp
    ${VST3_SDK_ROOT}/base/source/fdynlib.cpp
    ${VST3_SDK_ROOT}/base/source/fobject.cpp
    ${VST3_SDK_ROOT}/base/source/fstreamer.cpp
    ${VST3_SDK_ROOT}/base/source/fstring.cpp
    ${VST3_SDK_ROOT}/base/source/timer.cpp
    ${VST3_SDK_ROOT}/base/source/updatehandler.cpp
    ${VST3_SDK_ROOT}/base/thread/source/fcondition.cpp
    ${VST3_SDK_ROOT}/base/thread/source/flock.cpp
    ${VST3_SDK_ROOT}/pluginterfaces/base/conststringtable.cpp
    ${VST3_SDK_ROOT}/pluginterfaces/base/coreiids.cpp
    ${VST3_SDK_ROOT}/pluginterfaces/base/funknown.cpp
    ${VST3_SDK_ROOT}/pluginterfaces/base/ustring.cpp
    ${VST3_SDK_ROOT}/public.sdk/source/common/commoniids.cpp
    ${VST3_SDK_ROOT}/public.sdk/source/common/commonstringconvert.cpp
    ${VST3_SDK_ROOT}/public.sdk/source/common/memorystream.cpp
    $<$<PLATFORM_ID:Windows>:${VST3_SDK_ROOT}/public.sdk/source/common/threadchecker_win32.cpp>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:${VST3_SDK_ROOT}/public.sdk/source/common/threadchecker_linux.cpp>
    $<$<PLATFORM_ID:Darwin>:${VST3_SDK_ROOT}/public.sdk/source/common/threadchecker_mac.mm>
    ${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/connectionproxy.cpp
    ${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/eventlist.cpp
    ${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/hostclasses.cpp
    ${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/module.cpp
    $<$<PLATFORM_ID:Windows>:${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/module_win32.cpp>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/module_linux.cpp>
    $<$<PLATFORM_ID:Darwin>:${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/module_mac.mm>
    ${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/parameterchanges.cpp
    ${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/pluginterfacesupport.cpp
    ${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/plugprovider.cpp
    ${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/processdata.cpp
    ${VST3_SDK_ROOT}/public.sdk/source/vst/utility/stringconvert.cpp
    ${VST3_SDK_ROOT}/public.sdk/source/vst/vstinitiids.cpp
)
target_include_directories(obs-vst3-sdk PUBLIC ${VST3_SDK_ROOT})
target_compile_definitions(
  obs-vst3-sdk
  PUBLIC $<IF:$<CONFIG:Debug>,DEVELOPMENT=1,RELEASE=1> $<$<PLATFORM_ID:Windows>:NOMINMAX UNICODE _UNICODE>
)
target_compile_features(obs-vst3-sdk PUBLIC cxx_std_17)
set_target_properties(obs-vst3-sdk PROPERTIES POSITION_INDEPENDENT_CODE ON FOLDER plugins COMPILE_WARNING_AS_ERROR OFF)
# Vendored third-party code: do not let OBS's strict warning flags break the build.
if(MSVC)
  target_compile_options(obs-vst3-sdk PRIVATE /W0)
else()
  target_compile_options(obs-vst3-sdk PRIVATE -w)
endif()
target_link_libraries(
  obs-vst3-sdk
  PUBLIC
    $<$<PLATFORM_ID:Windows>:ole32>
    $<$<PLATFORM_ID:Windows>:shell32>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:${CMAKE_DL_LIBS}>
    "$<$<PLATFORM_ID:Darwin>:$<LINK_LIBRARY:FRAMEWORK,CoreFoundation.framework>>"
)

# --- OBS module ---
add_library(obs-vst3 MODULE)
add_library(OBS::vst3 ALIAS obs-vst3)

find_package(Qt6 REQUIRED Widgets)

target_sources(
  obs-vst3
  PRIVATE obs-vst3.cpp vst3-host.cpp vst3-host.hpp vst3-editor.cpp vst3-editor.hpp
)

target_link_libraries(obs-vst3 PRIVATE OBS::libobs Qt::Widgets obs-vst3-sdk)
# the VST3 SDK headers set #pragma pack on purpose (its ABI); clang warns about it in every includer
target_compile_options(obs-vst3 PRIVATE $<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wno-pragma-pack>)

set_target_properties_obs(obs-vst3 PROPERTIES FOLDER plugins PREFIX "" AUTOMOC ON AUTOUIC ON AUTORCC ON)
