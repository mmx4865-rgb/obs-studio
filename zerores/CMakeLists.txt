cmake_minimum_required(VERSION 3.22)
project(ZeroRes VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(APPLE)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "10.13" CACHE STRING "")
  set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "")
endif()

option(ZERORES_BUILD_PLUGIN "Build the JUCE plug-in" ON)
option(ZERORES_BUILD_CLAP "Also build a CLAP plug-in (clap-juce-extensions)" ON)
option(ZERORES_BUILD_TESTS "Build engine tests" ON)
set(ZERORES_JUCE_PATH "" CACHE PATH "Local JUCE checkout (empty = download)")
set(ZERORES_CLAP_JUCE_PATH "" CACHE PATH "Local clap-juce-extensions checkout (empty = download)")

# ---------------------------------------------------------------- engine
add_library(zerores_engine STATIC source/dsp/Engine.cpp source/dsp/Engine.h)
target_include_directories(zerores_engine PUBLIC source)
find_package(Threads REQUIRED)
target_link_libraries(zerores_engine PUBLIC Threads::Threads)
if(MSVC)
  target_compile_options(zerores_engine PRIVATE /W4)
else()
  target_compile_options(zerores_engine PRIVATE -Wall -Wextra)
endif()

if(ZERORES_BUILD_TESTS)
  enable_testing()
  add_executable(engine_test tests/engine_test.cpp)
  target_link_libraries(engine_test PRIVATE zerores_engine)
  add_test(NAME engine_test COMMAND engine_test)
endif()

if(NOT ZERORES_BUILD_PLUGIN)
  return()
endif()

# ---------------------------------------------------------------- JUCE
include(FetchContent)
if(ZERORES_JUCE_PATH)
  add_subdirectory(${ZERORES_JUCE_PATH} ${CMAKE_BINARY_DIR}/JUCE EXCLUDE_FROM_ALL)
else()
  FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
                            GIT_TAG 9.0.6 GIT_SHALLOW ON)
  FetchContent_MakeAvailable(JUCE)
endif()

set(ZERORES_FORMATS VST3)
if(APPLE)
  list(APPEND ZERORES_FORMATS AU)
endif()
if(UNIX AND NOT APPLE)
  list(APPEND ZERORES_FORMATS LV2)
endif()
# AAX needs the Avid AAX SDK + PACE signing: juce_set_aax_sdk_path(...) then add AAX here.

juce_add_plugin(ZeroRes
  COMPANY_NAME "ZeroRes"
  PRODUCT_NAME "ZeroRes"
  PLUGIN_MANUFACTURER_CODE Zrrs
  PLUGIN_CODE Zrs1
  BUNDLE_ID com.zerores.zerores
  FORMATS ${ZERORES_FORMATS}
  IS_SYNTH FALSE
  NEEDS_MIDI_INPUT FALSE
  NEEDS_MIDI_OUTPUT FALSE
  IS_MIDI_EFFECT FALSE
  EDITOR_WANTS_KEYBOARD_FOCUS FALSE
  COPY_PLUGIN_AFTER_BUILD FALSE
  VST3_CATEGORIES Fx EQ Dynamics
  AU_MAIN_TYPE kAudioUnitType_Effect
  LV2URI "https://zerores.invalid/plugins/zerores"
  LV2_SHARED_LIBRARY_NAME ZeroRes)

target_sources(ZeroRes PRIVATE
  source/PluginProcessor.cpp source/PluginProcessor.h
  source/PluginEditor.cpp source/PluginEditor.h source/Presets.h
  source/ui/GraphView.cpp source/ui/GraphView.h source/ui/Theme.h source/ui/Widgets.h)

target_compile_definitions(ZeroRes PUBLIC
  JUCE_WEB_BROWSER=0
  JUCE_USE_CURL=0
  JUCE_VST3_CAN_REPLACE_VST2=0
  JUCE_DISPLAY_SPLASH_SCREEN=0)

target_link_libraries(ZeroRes
  PRIVATE zerores_engine juce::juce_audio_utils juce::juce_dsp
  PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_lto_flags
         juce::juce_recommended_warning_flags)

# ---------------------------------------------------------------- CLAP
if(ZERORES_BUILD_CLAP)
  if(ZERORES_CLAP_JUCE_PATH)
    add_subdirectory(${ZERORES_CLAP_JUCE_PATH} ${CMAKE_BINARY_DIR}/clap-juce-extensions EXCLUDE_FROM_ALL)
  else()
    FetchContent_Declare(clap-juce-extensions
      GIT_REPOSITORY https://github.com/free-audio/clap-juce-extensions.git
      GIT_TAG main GIT_SHALLOW ON GIT_SUBMODULES_RECURSE ON)
    FetchContent_MakeAvailable(clap-juce-extensions)
  endif()
  clap_juce_extensions_plugin(TARGET ZeroRes
    CLAP_ID "com.zerores.zerores"
    CLAP_FEATURES audio-effect equalizer mixing mastering stereo mono)
endif()
