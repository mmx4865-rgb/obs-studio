add_subdirectory(aja-output-ui)
add_subdirectory(decklink-captions)
add_subdirectory(decklink-output-ui)
add_subdirectory(frontend-tools)
# clean-up of the removed Windows DSP mode: nothing to clean up on macOS
if(NOT OS_MACOS)
  add_subdirectory(dsp-mode)
endif()
add_subdirectory(obs-multi-rtmp)
