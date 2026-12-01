cmake_minimum_required(VERSION 3.28...3.30)

option(ENABLE_DEVICE_OUTPUT "Enable the 'Output to Device' audio filter" ON)

if(NOT ENABLE_DEVICE_OUTPUT)
  target_disable(obs-device-output)
  return()
endif()

add_library(obs-device-output MODULE)
add_library(OBS::device-output ALIAS obs-device-output)

target_sources(obs-device-output PRIVATE device-output.cpp clock-ring.hpp)
target_compile_features(obs-device-output PRIVATE cxx_std_17)
target_link_libraries(obs-device-output PRIVATE OBS::libobs)
if(WIN32)
  target_link_libraries(obs-device-output PRIVATE avrt ole32)
endif()

set_target_properties_obs(obs-device-output PROPERTIES FOLDER plugins PREFIX "")
