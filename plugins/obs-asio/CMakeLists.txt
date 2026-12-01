cmake_minimum_required(VERSION 3.28...3.30)

option(ENABLE_ASIO "Enable ASIO input / output (Windows)" ON)
option(ENABLE_ASIO_MOCK "Build the ASIO plugin with a simulated driver on non-Windows platforms (tests)" OFF)

if(NOT ENABLE_ASIO OR (NOT WIN32 AND NOT ENABLE_ASIO_MOCK))
  target_disable(obs-asio)
  return()
endif()

add_library(obs-asio MODULE)
add_library(OBS::asio ALIAS obs-asio)

target_sources(obs-asio PRIVATE asio-plugin.cpp asio-host.cpp asio-host.hpp asio-backend.hpp)
if(WIN32)
  target_sources(obs-asio PRIVATE asio-backend-win.cpp asio-abi.h)
  target_link_libraries(obs-asio PRIVATE OBS::frontend-api ole32)
else()
  target_sources(obs-asio PRIVATE asio-backend-mock.cpp)
endif()
target_compile_features(obs-asio PRIVATE cxx_std_17)
target_link_libraries(obs-asio PRIVATE OBS::libobs)

set_target_properties_obs(obs-asio PROPERTIES FOLDER plugins PREFIX "")
