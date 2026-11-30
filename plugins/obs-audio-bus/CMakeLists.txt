cmake_minimum_required(VERSION 3.28...3.30)

option(ENABLE_AUDIO_BUS "Enable DAW-style audio bus routing (Send filter / Bus Return source)" ON)

if(NOT ENABLE_AUDIO_BUS)
  target_disable(obs-audio-bus)
  return()
endif()

add_library(obs-audio-bus MODULE)
add_library(OBS::audio-bus ALIAS obs-audio-bus)

target_sources(obs-audio-bus PRIVATE audio-bus.cpp)
target_compile_features(obs-audio-bus PRIVATE cxx_std_17)
target_link_libraries(obs-audio-bus PRIVATE OBS::libobs)

set_target_properties_obs(obs-audio-bus PROPERTIES FOLDER plugins PREFIX "")
