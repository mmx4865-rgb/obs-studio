# StudioPulse: CHZZK and CIME chat docks (official Open APIs)
cmake_minimum_required(VERSION 3.28...3.30)

find_package(Qt6 REQUIRED Widgets Network)

add_library(platform-chat MODULE)
add_library(OBS::platform-chat ALIAS platform-chat)

target_sources(platform-chat PRIVATE platform-chat.cpp platform-chat.hpp websocket-client.cpp websocket-client.hpp)

target_link_libraries(platform-chat PRIVATE OBS::libobs OBS::frontend-api Qt::Widgets Qt::Network)

set_target_properties_obs(platform-chat PROPERTIES FOLDER frontend PREFIX "" AUTOMOC ON)
