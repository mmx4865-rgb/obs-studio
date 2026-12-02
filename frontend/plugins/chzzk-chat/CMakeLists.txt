# StudioPulse: CHZZK chat dock (official CHZZK Open API)
cmake_minimum_required(VERSION 3.28...3.30)

find_package(Qt6 REQUIRED Widgets Network)

add_library(chzzk-chat MODULE)
add_library(OBS::chzzk-chat ALIAS chzzk-chat)

target_sources(chzzk-chat PRIVATE chzzk-chat.cpp chzzk-chat.hpp websocket-client.cpp websocket-client.hpp)

target_link_libraries(chzzk-chat PRIVATE OBS::libobs OBS::frontend-api Qt::Widgets Qt::Network)

set_target_properties_obs(chzzk-chat PROPERTIES FOLDER frontend PREFIX "" AUTOMOC ON)
