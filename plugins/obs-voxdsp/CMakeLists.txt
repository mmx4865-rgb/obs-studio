cmake_minimum_required(VERSION 3.28...3.30)

option(ENABLE_VOXDSP "Enable the VoxDSP loopback source" ON)

if(NOT ENABLE_VOXDSP)
  target_disable(obs-voxdsp)
  return()
endif()

add_library(obs-voxdsp MODULE)
add_library(OBS::voxdsp ALIAS obs-voxdsp)

target_sources(obs-voxdsp PRIVATE voxdsp-source.c)
target_link_libraries(obs-voxdsp PRIVATE OBS::libobs)
if(OS_LINUX OR OS_FREEBSD OR OS_OPENBSD)
  target_link_libraries(obs-voxdsp PRIVATE rt ${CMAKE_DL_LIBS})
endif()

set_target_properties_obs(obs-voxdsp PROPERTIES FOLDER plugins PREFIX "")
