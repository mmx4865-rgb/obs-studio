# obs-multi-rtmp 0.8.0.0 (https://github.com/sorayuki/obs-multi-rtmp, GPL-2.0), built inside OBS VOX
cmake_minimum_required(VERSION 3.28...3.30)

find_package(Qt6 REQUIRED Widgets Core)

add_library(obs-multi-rtmp MODULE)
add_library(OBS::obs-multi-rtmp ALIAS obs-multi-rtmp)

set(CMAKE_PROJECT_NAME_SAVED "${CMAKE_PROJECT_NAME}")
set(PLUGIN_SUPPORT_NAME obs-multi-rtmp)
set(PLUGIN_SUPPORT_VERSION 0.8.0.0)
file(READ src/plugin-support.c.in _ps)
string(REPLACE "@CMAKE_PROJECT_NAME@" "${PLUGIN_SUPPORT_NAME}" _ps "${_ps}")
string(REPLACE "@CMAKE_PROJECT_VERSION@" "${PLUGIN_SUPPORT_VERSION}" _ps "${_ps}")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/plugin-support.c" CONTENT "${_ps}")

target_sources(
  obs-multi-rtmp
  PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/plugin-support.c"
    src/plugin-support.h
    src/pch.h
    src/obs-multi-rtmp.h
    src/obs-multi-rtmp.cpp
    src/edit-widget.h
    src/edit-widget.cpp
    src/edit-targets-dialog.h
    src/edit-targets-dialog.cpp
    src/push-widget.h
    src/push-widget.cpp
    src/json-util.hpp
    src/output-config.h
    src/output-config.cpp
    src/obs-properties-widget.h
    src/obs-properties-widget.cpp
    src/protocols.h
    src/protocols.cpp
    src/helpers.h
    src/helpers.cpp
)

target_include_directories(obs-multi-rtmp PRIVATE src dep/nlohmann-json)

target_link_libraries(obs-multi-rtmp PRIVATE OBS::libobs OBS::frontend-api Qt::Core Qt::Widgets)

if(OS_WINDOWS)
  target_compile_options(obs-multi-rtmp PRIVATE /utf-8)
endif()

set_target_properties_obs(obs-multi-rtmp PROPERTIES FOLDER frontend PREFIX "" AUTOMOC ON AUTOUIC ON AUTORCC ON)
