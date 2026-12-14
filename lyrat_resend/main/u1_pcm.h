// Sample formats of the U1 bus (variant D, step 1): plain C, the PC builds it too.
//
// The bus of U1 runs I2S Philips, 16 kHz, two 32-bit slots (64 BCLK per frame: the PCM5102A runs its PLL from BCLK
// only at 64 fs at 16 kHz, goal 506). The MEMS microphone (ICS-43434, spare INMP441) sends 24 bits MSB first in the
// left slot (L/R pin to GND) and leaves the other slot high-impedance (100 kOhm to GND on N-AUD: zeros). The firmware
// above works on 16-bit stereo frames as with the ES8388 of the LyraT.
#pragma once

#include <stddef.h>
#include <stdint.h>

// Microphone: 32-bit stereo words in, 16-bit stereo out (the same sample in both slots, as the LyraT's L+R average
// expects). The slot is the louder of the two in this frame, so a swapped slot order cannot silence the microphone.
// gain_q8: linear gain applied to the 24-bit sample before it becomes 16-bit (256 = the top 16 bits as they are).
// Returns the slot taken: 0 left, 1 right.
int u1_pcm_from_mic(const int32_t *words, int16_t *stereo, size_t frames, int32_t gain_q8);

// Headphones: 16-bit stereo in, 32-bit stereo words out for the DAC, scaled by vol_q15 (32767 = unity).
void u1_pcm_to_dac(const int16_t *stereo, int32_t *words, size_t frames, int32_t vol_q15);

// dB (0..40) to the gain_q8 of u1_pcm_from_mic; percent (0..100) to the vol_q15 of u1_pcm_to_dac.
int32_t u1_pcm_gain_q8(int db);
int32_t u1_pcm_vol_q15(int percent);
// Headphone volume in dB (plan u1-audio-fix goal 002: 0.5 dB steps from the PC) to vol_q15; U1_VOL_DB_OFF or lower
// is silence, above 0 dB is 0 dB.
#define U1_VOL_DB_OFF  (-60.0f)
int32_t u1_pcm_vol_q15_db(float db);
