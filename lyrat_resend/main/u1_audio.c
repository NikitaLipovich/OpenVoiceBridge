// Audio of the U1 board, see u1_audio.h. Pins: platform/components/plat_core/include/plat_pins.h (wires of goal 508).
#include "sdkconfig.h"
#include "u1_audio.h"

#include <math.h>
#include <stdlib.h>

#include "driver/i2s_std.h"
#include "esp_log.h"
#include "plat_pins.h"
#include "psram_guard.h"
#include "u1_pcm.h"

static const char *TAG = "U1AUD";

#define U1_SAMPLE_RATE  16000
#define U1_MAX_FRAMES   240     // one frame of main.c (SAMPLES_PER_FRAME); 480 cost 7.7 KB of RAM for nothing

static i2s_chan_handle_t s_tx, s_rx;
static volatile int32_t s_gain_q8, s_vol_q15;
static volatile int s_gain_db = U1_MIC_GAIN_DB_DEFAULT, s_vol = U1_VOL_DEFAULT, s_slot;
static volatile float s_vol_db;         // what u1_audio_set_vol_db() last put in effect
static volatile bool s_vol_in_path;     // goal u1-audio-fix/005: hp_path applies the volume
static int32_t s_rx_words[U1_MAX_FRAMES * 2], s_tx_words[U1_MAX_FRAMES * 2];
// Goal u1-audio-fix/005 incident 001: the clock source can change at run time. u1_audio_set_apll only asks; the writer
// (i2s_tx_task) makes the change between two writes. The driver's disable stops a read in progress by itself, so no
// lock of ours is needed (005 #003: a mutex shared with the reader starved the console task and hung U1).
static volatile bool s_apll;
static volatile int s_apll_req = -1;    // -1 none, else the source asked for

esp_err_t u1_audio_init(int frames_per_dma)
{
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    // Goal u1-panic/002: without PSRAM the 2 x 8 DMA buffers (30 KB) left too little RAM; 6 x 15 ms per direction
    // still covers a late task and plays 30 ms less of old sound to the DAC. At run time (plan u1-stand-fix goal 003):
    // a build with PSRAM may start without it (psram_guard.h).
    chan.dma_desc_num = psram_present() ? 8 : 6;
    chan.dma_frame_num = frames_per_dma;
    chan.auto_clear = true;            // a late writer gives the DAC silence, not old sound in a loop
    esp_err_t err = i2s_new_channel(&chan, &s_tx, &s_rx);
    if (err != ESP_OK) return err;

    // 64 BCLK per frame (two 32-bit slots): the PCM5102A without SCK runs its PLL from BCLK only at 64 fs at 16 kHz,
    // and the MEMS microphone needs 64 SCK per WS anyway.
    i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(U1_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = U1_PIN_I2S0_BCK,
            .ws = U1_PIN_I2S0_WS,
            .dout = U1_PIN_I2S0_DOUT,
            .din = U1_PIN_I2S0_DIN,
        },
    };
    if ((err = i2s_channel_init_std_mode(s_tx, &cfg)) != ESP_OK) return err;
    if ((err = i2s_channel_init_std_mode(s_rx, &cfg)) != ESP_OK) return err;
    if ((err = i2s_channel_enable(s_tx)) != ESP_OK) return err;
    if ((err = i2s_channel_enable(s_rx)) != ESP_OK) return err;
    u1_audio_set_gain_db(s_gain_db);
    u1_audio_set_vol(s_vol);
    ESP_LOGI(TAG, "I2S0 master %d Hz 2x32 bit: BCLK %d WS %d DOUT(DL) %d DIN(UL) %d, mic gain %d dB, vol %d",
             U1_SAMPLE_RATE, U1_PIN_I2S0_BCK, U1_PIN_I2S0_WS, U1_PIN_I2S0_DOUT, U1_PIN_I2S0_DIN, s_gain_db, s_vol);
    return ESP_OK;
}

bool u1_audio_read(int16_t *stereo, size_t frames)
{
    if (!s_rx || frames > U1_MAX_FRAMES) return false;
    size_t got = 0;
    esp_err_t err = i2s_channel_read(s_rx, s_rx_words, frames * 2 * sizeof(int32_t), &got, 1000);
    if (err != ESP_OK || got != frames * 2 * sizeof(int32_t)) return false;
    s_slot = u1_pcm_from_mic(s_rx_words, stereo, frames, s_gain_q8);
    return true;
}

static void clock_switch(bool on)
{
    i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(U1_SAMPLE_RATE);
    clk.clk_src = on ? I2S_CLK_SRC_APLL : I2S_CLK_SRC_DEFAULT;
    // RX first: its read in progress ends on its next DMA buffer while the clock still runs
    esp_err_t e2 = i2s_channel_disable(s_rx), e1 = i2s_channel_disable(s_tx);
    esp_err_t e3 = i2s_channel_reconfig_std_clock(s_tx, &clk), e4 = i2s_channel_reconfig_std_clock(s_rx, &clk);
    if (e3 != ESP_OK || e4 != ESP_OK) {         // back to what worked
        clk.clk_src = s_apll ? I2S_CLK_SRC_APLL : I2S_CLK_SRC_DEFAULT;
        i2s_channel_reconfig_std_clock(s_tx, &clk);
        i2s_channel_reconfig_std_clock(s_rx, &clk);
    } else {
        s_apll = on;
    }
    esp_err_t e5 = i2s_channel_enable(s_tx), e6 = i2s_channel_enable(s_rx);
    ESP_LOGI(TAG, "I2S clock %s (%d Hz): disable %d/%d reconfig %d/%d enable %d/%d", s_apll ? "APLL" : "PLL_F160M",
             U1_SAMPLE_RATE, e1, e2, e3, e4, e5, e6);
}

bool u1_audio_write(const int16_t *stereo, size_t frames)
{
    if (!s_tx || frames > U1_MAX_FRAMES) return false;
    int req = s_apll_req;
    if (req >= 0) {
        s_apll_req = -1;
        if ((req != 0) != s_apll) clock_switch(req != 0);
    }
    u1_pcm_to_dac(stereo, s_tx_words, frames, s_vol_in_path ? 32767 : s_vol_q15);
    size_t done = 0;
    esp_err_t err = i2s_channel_write(s_tx, s_tx_words, frames * 2 * sizeof(int32_t), &done, 1000);
    return err == ESP_OK && done == frames * 2 * sizeof(int32_t);
}

int u1_audio_set_gain_db(int db)
{
    if (db >= 0 && db <= 40) {
        s_gain_db = db;
        s_gain_q8 = u1_pcm_gain_q8(db);
    }
    return s_gain_db;
}

int u1_audio_set_vol(int percent)
{
    if (percent >= 0 && percent <= 100) {
        s_vol = percent;
        s_vol_q15 = u1_pcm_vol_q15(percent);
        s_vol_db = percent ? 20.0f * log10f((float)percent / 100.0f) : U1_VOL_DB_OFF;
    }
    return s_vol;
}

float u1_audio_set_vol_db(float db)
{
    if (db != db) return s_vol_db;
    if (db > 0.0f) db = 0.0f;
    if (db < U1_VOL_DB_OFF) db = U1_VOL_DB_OFF;
    s_vol_db = db;
    s_vol_q15 = u1_pcm_vol_q15_db(db);
    s_vol = db <= U1_VOL_DB_OFF ? 0 : (int)lroundf(100.0f * powf(10.0f, db / 20.0f));
    return db;
}

float u1_audio_vol_db(void) { return s_vol_db; }

bool u1_audio_set_apll(bool on)
{
    if (!s_tx || !s_rx) return s_apll;
    s_apll_req = on ? 1 : 0;        // made by the writer before its next frame
    return on;
}

void u1_audio_vol_in_path(bool on) { s_vol_in_path = on; }

int u1_audio_mic_slot(void) { return s_slot; }
