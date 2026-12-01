cmake_minimum_required(VERSION 3.28...3.30)

find_package(Qt6 REQUIRED Widgets)

add_library(dsp-mode MODULE)
add_library(OBS::dsp-mode ALIAS dsp-mode)

target_sources(dsp-mode PRIVATE dsp-mode.cpp default-device.cpp default-device.hpp karaoke-setup.cpp karaoke-setup.hpp)
target_compile_features(dsp-mode PRIVATE cxx_std_17)
target_link_libraries(dsp-mode PRIVATE OBS::frontend-api OBS::libobs Qt::Widgets)
if(OS_WINDOWS)
  target_link_libraries(dsp-mode PRIVATE ole32)
endif()

set_target_properties_obs(dsp-mode PROPERTIES FOLDER frontend PREFIX "" AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
