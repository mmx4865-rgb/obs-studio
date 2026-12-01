#pragma once

#include <string>

/* Tools menu: "Set up singing stream" dialog. */
void karaoke_setup_open(void *);

/* DSP mode, for the dialog */
bool dsp_mode_has_devices();
bool dsp_mode_enabled();
std::string dsp_mode_enable_singing(int sync_ms);
void dsp_mode_disable_singing();
