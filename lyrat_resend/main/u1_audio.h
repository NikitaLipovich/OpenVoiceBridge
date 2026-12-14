// Audio of the U1 board (variant D, step 1): I2S0 master on the bus of plat_pins.h, MEMS microphone in, PCM5102A out,
// no codec, no I2C, no MCLK. The LyraT build uses the ES8388 in main.c instead; main.c picks one by BOARD_U1.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "u1_pcm.h"     // U1_VOL_DB_OFF

#define U1_MIC_GAIN_DB_DEFAULT  0    // the top 16 of the 24 bits as they are: never saturates; the gain toward the phone is
                                     // the AGC of ul_gain.c (u1-audio-fix 003: 18 saturated 24 k samples of a call). Was 18.
#define U1_VOL_DEFAULT          100

esp_err_t u1_audio_init(int frames_per_dma);
// 16-bit stereo, frames sample pairs; true when the whole frame went through.
bool u1_audio_read(int16_t *stereo, size_t frames);
bool u1_audio_write(const int16_t *stereo, size_t frames);
int u1_audio_set_gain_db(int db);      // microphone gain, 0..40 dB; returns the value now in use
int u1_audio_set_vol(int percent);     // headphone volume, 0..100; returns the value now in use
// Headphone volume in dB, U1_VOL_DB_OFF (silence) .. 0 (plan u1-audio-fix goal 002, the registry's vol_db); returns
// the value now in use. u1_audio_set_vol(percent) is the same scale: percent = 100 * 10^(dB/20).
float u1_audio_set_vol_db(float db);
float u1_audio_vol_db(void);           // the volume now in effect, dB (U1_VOL_DB_OFF = silence)
// Goal u1-audio-fix/005: true when the headphone path (hp_path_ctl.h) applies the volume with a ramp before its
// limiter; u1_audio_write then writes the samples at unity.
void u1_audio_vol_in_path(bool on);
// Goal u1-audio-fix/005 incident 001: the I2S clock from the APLL (exact 1.024 MHz BCLK for the PLL of the PCM5102A)
// or from PLL_F160M (fractional divider, the default). Only asks: the writer makes the change before its next frame
// (none while no sound goes to the DAC). Returns the source asked for.
bool u1_audio_set_apll(bool on);
int u1_audio_mic_slot(void);           // slot the microphone was found in last: 0 left, 1 right
