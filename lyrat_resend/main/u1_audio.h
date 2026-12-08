// Audio of the U1 board (variant D, step 1): I2S0 master on the bus of plat_pins.h, MEMS microphone in, PCM5102A out,
// no codec, no I2C, no MCLK. The LyraT build uses the ES8388 in main.c instead; main.c picks one by BOARD_U1.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define U1_MIC_GAIN_DB_DEFAULT  18   // ICS-43434 -26 dBFS at 94 dB SPL: speech lands near the LyraT's level before mic_gain
#define U1_VOL_DEFAULT          100

esp_err_t u1_audio_init(int frames_per_dma);
// 16-bit stereo, frames sample pairs; true when the whole frame went through.
bool u1_audio_read(int16_t *stereo, size_t frames);
bool u1_audio_write(const int16_t *stereo, size_t frames);
int u1_audio_set_gain_db(int db);      // microphone gain, 0..40 dB; returns the value now in use
int u1_audio_set_vol(int percent);     // headphone volume, 0..100; returns the value now in use
int u1_audio_mic_slot(void);           // slot the microphone was found in last: 0 left, 1 right
