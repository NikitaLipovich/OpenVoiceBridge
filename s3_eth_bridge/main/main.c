// ESP32-S3-ETH, stage 3: passive listener on the I2S bus of the LyraT, both lines sent to the PC by UDP, and the
// commands of the PC relayed to the LyraT over a framed UART (docs/S3_UART.md).
//
// Every pin wired to the LyraT is an input here, so this firmware cannot drive the codec bus, and
// pins_check() re-reads the hardware registers to prove it. The one exception is GPIO1, the UART TX: it drives the line
// only while the LyraT is proven alive by a valid frame, and goes back to an input when the frames stop. Status goes to
// the USB console.
//
// Network: Wi-Fi station by default (the owner, 2026-11-17: no Ethernet cable, it brings the PC's ground into the I2S
// tap). The network name and password come from main/ota_secrets.h, which git ignores; without them there is no
// network and the board is flashed over USB only. Build with -DS3_NET_ETH=1 for the old W5500 path.
//
// No address is built in. The PC sends "TAP1 <call> <mic>" to UDP port 5006, by broadcast until
// it knows this board, and repeats it. The streams then go to the sender's address, ports 5004 (call) and
// 5005 (mic), until no request came for LEASE_MS or "TAP0" arrives. <call> and <mic> pick the slots: L, R, LR or M
// (one channel, L + R). "TAP1 <call> <mic> Z" asks for coded packets (version 2, s3_codec.h: lossless, about a quarter
// of the bytes; u1-audio-fix 001). Each request is answered on its source port with one line of JSON counters.
//
// Updates over the network (UDP 5007, also of the LyraT through the UART) and the debug log of both boards (UDP 5008):
// s3_ota.c and s3_dbglog.c, docs/OTA.md.
//
// Control channel on the same port, answered on the source port of the request:
//   UC <seq> <command>   relay one console command; the answer is "UR <seq> <status>\n<text>", the frame's own status
//                        or 3 when the TX is off. The PC repeats on a timeout with the same seq, the LyraT then answers
//                        from its copy without running the command again.
//   UQ                   JSON counters of the UART, without starting the streams
//   UI                   JSON of the Wi-Fi link: channel, second channel, bandwidth, protocols, RSSI
//   UT 0|1|A             TX off, on, or following the LyraT (default)
//   UB <baud>            baud rate of this end
//   UW <hex>             raw bytes onto the line, for tests of the LyraT's parser; refused when the TX is off
//   UX <boot>            restart this board in RESTART_DELAY_MS, only when <boot> is its boot id (a repeat after the
//                        restart is refused): "UX <boot> 1" restarting, "UX <boot> 0" not this boot. Goal 093: without
//                        USB nothing else restarts the S3
//   UP [<qdbm>]          Wi-Fi transmit power cap in 0.25 dBm (8..84) now, until the next start; without a value only
//                        read. "UP <applied qdbm> <esp_err>"; also in the stat line as txp=. -1: no Wi-Fi in this build
//   UO <s>               Wi-Fi off in 300 ms for <s> seconds (1..300), then on again by itself with the same power cap
//                        (goal 100: the LyraT's Bluetooth with no 2.4 GHz transmitter next to it). "UO <s> <err>": 0
//                        going off, 1 bad value, 2 already off, 3 no Wi-Fi in this build. Nothing is heard meanwhile
//                        (no log, no commands). Guard (#001): no IP <s> + 90 s after the command restarts the board
//   U1RST [<ms>]         reset U1 of variant D: its EN low for <ms> (default 200, 20..2000) through GPIO21 (wire EN1,
//                        R10), GPIO0 of U1 left alone, so U1 starts its app as usual. "U1RST <ms> 0" pulsing, "U1RST <ms>
//                        1" a pulse already running, 2 bad value (u1-audio-fix 007)
//   U1BOOT               U1 into its ROM download mode: GPIO47 (wire B01, R11, U1 GPIO0) low, EN pulse, GPIO0 held
//                        U1BOOT_HOLD_MS after EN rises. For a future ROM flasher only; U1 stays in the loader until
//                        U1RST. "U1BOOT <ms> 0|1"
//                        Both pins are inputs without pulls at rest and only ever pulled low (open drain): the EN button
//                        of U1 and its own start are not disturbed, and a restart of this board releases them.
//
// Stream packet, little endian, PCM 16 bit after the header (version 2: the blocks of s3_codec.h instead):
//   0  'S' '3'   2  version   3  stream (0 call, 1 mic)   4  u32 seq (per stream, since boot)
//   8  u32 frame of the first sample, counted from the start of this I2S channel
//   12 u16 boot id   14 u8 channels   15 u8 frames/8   16 u32 I2S overflows   20 u32 send failures
//
//   LyraT I2S header         S3
//   SCLK   GPIO5             GPIO15
//   LRCK   GPIO25            GPIO16
//   DSDIN  GPIO26 (to phones) GPIO17
//   ASDOUT GPIO35 (from mic)  GPIO18
//   GND                      GND
//   MCLK and 3.3 V stay unconnected.

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/spi_master.h"
#include "driver/uart.h"
#include "ctl_frame.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_check.h"
#include "esp_app_desc.h"
#include "esp_eth.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/queue.h"
#include "nvs_flash.h"
#include "s3_link.h"
#include "s3_codec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <errno.h>
#include "soc/gpio_periph.h"
#include "soc/gpio_reg.h"
#include "soc/io_mux_reg.h"

static const char *TAG = "s3eth";

#ifndef S3_NET_ETH
#define S3_NET_ETH 0            // 0: Wi-Fi station (default), 1: W5500 Ethernet
#endif
#if __has_include("ota_secrets.h")
#include "ota_secrets.h"
#endif
#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASS
#define WIFI_PASS ""
#endif
// Optional cap of the Wi-Fi transmit power in 0.25 dBm (8..84), to disturb the LyraT's Bluetooth less; 0 keeps the default.
#ifndef WIFI_MAX_TX_QDBM
#define WIFI_MAX_TX_QDBM 0
#endif

#define PIN_I2S_BCK     GPIO_NUM_15
#define PIN_I2S_WS      GPIO_NUM_16
#define PIN_I2S_DSDIN   GPIO_NUM_17
#define PIN_I2S_ASDOUT  GPIO_NUM_18
#define PIN_UART_TX     GPIO_NUM_1     // an input unless the UART task made it an output
#define PIN_UART_RX     GPIO_NUM_2     // always an input

// Remote reset of U1 (u1-audio-fix 007). GPIO47 is in the 1.8 V domain of the N16R16VA: it is only ever pulled low.
#define PIN_U1_EN       GPIO_NUM_21
#define PIN_U1_IO0      GPIO_NUM_47
#define U1RST_MS_DEFAULT 200
#define U1RST_MS_MIN    20
#define U1RST_MS_MAX    2000
#define U1BOOT_HOLD_MS  100

#define PIN_ETH_MISO    GPIO_NUM_12
#define PIN_ETH_MOSI    GPIO_NUM_11
#define PIN_ETH_SCLK    GPIO_NUM_13
#define PIN_ETH_CS      GPIO_NUM_14
#define PIN_ETH_RST     GPIO_NUM_9
#define PIN_ETH_INT     GPIO_NUM_10

#define SAMPLE_RATE     16000          // same as the LyraT: 16 kHz, 16-bit stereo, Philips
// Slot width of the bus listened to: 16 on the LyraT, 32 on U1 of variant D (64 BCLK per frame for the PCM5102A and the
// MEMS microphone; idf.py -D S3_BUS_SLOT_BITS=32, lyrat_resend/docs/U1_STEP1.md). The PC always gets 16-bit samples:
// the top half of each 32-bit slot.
#ifndef S3_BUS_SLOT_BITS
#define S3_BUS_SLOT_BITS 16
#endif
#define DMA_FRAMES      240
#define STATUS_MS       2000
#define READ_TIMEOUT_MS 200

#define PORT_CALL       5004
#define PORT_MIC        5005
#define PORT_REQUEST    5006
#define PORT_SENT       5009           // goal 112: the LyraT's mSBC frames to the phone (CTL_T_SENT)
#define LEASE_MS        5000
#define HEADER_BYTES    24
#define PACKET_VERSION  1
#define PACKET_CODED    2              // the payload of s3_codec.h instead of the PCM, when the PC asked with "Z"

// M: one channel, L + R with saturation. U1 of variant D has one MEMS microphone in one slot and exact zeros in the
// other, so M is that microphone whichever slot it is wired to, at half the bytes of LR (u1-audio-fix 001).
typedef enum { SLOT_L = 0, SLOT_R = 1, SLOT_LR = 2, SLOT_M = 3 } slot_sel_t;

typedef struct {
    const char *name;
    uint8_t stream;
    uint16_t port;
    i2s_chan_handle_t rx;
    volatile slot_sel_t slots;
    volatile uint32_t seq;
    volatile uint32_t total_frames;    // since the channel started
    volatile uint32_t overflows;       // DMA blocks the task did not take in time: lost on this board
    volatile uint32_t sent;
    volatile uint32_t send_fail;
    volatile uint32_t frames;          // stereo frames since the last report
    volatile uint32_t timeouts;
    volatile int peak_l;
    volatile int peak_r;
} listener_t;

#define CTL_UART        UART_NUM_1
#define CTL_RX_RING     4096
#define CTL_TX_RING     2048
#define CTL_TX_RELEASE_MS 5000         // no valid frame for this long: the LyraT may be off, stop driving its pin
#define CTL_ST_NO_TX    3
#define TX_MODE_OFF     0
#define TX_MODE_ON      1
#define TX_MODE_AUTO    2
#ifndef CTL_TX_MODE_BOOT
#define CTL_TX_MODE_BOOT TX_MODE_AUTO
#endif
#define RESTART_DELAY_MS 500           // "UX": the reply leaves first

static listener_t s_call = {.name = "dsdin", .stream = 0, .port = PORT_CALL, .slots = SLOT_LR};
static listener_t s_mic = {.name = "asdout", .stream = 1, .port = PORT_MIC, .slots = SLOT_LR};

static volatile bool s_coded;         // the last TAP1 asked for coded packets
static volatile uint32_t s_dest_ip;    // network order, 0 when nobody asked
static volatile int64_t s_lease_until_us;
static uint16_t s_boot_id;
static volatile bool s_pins_ok;

static volatile bool s_link_up;
static volatile bool s_got_ip;
static volatile bool s_eth_ok;
static esp_err_t s_i2s_call_err = ESP_FAIL, s_i2s_mic_err = ESP_FAIL, s_uart_err = ESP_FAIL;
static char s_ip[16] = "-";

static SemaphoreHandle_t s_tx_lock;    // the state of the TX pin and pins_check() must see each other whole
static volatile int s_tx_mode = CTL_TX_MODE_BOOT;
static volatile bool s_tx_on;
static volatile int s_ctl_baud = CTL_BAUD_DEFAULT;
static ctl_parser_t s_ctl_parser;
static int s_req_sock = -1;
static SemaphoreHandle_t s_peer_lock;
static struct sockaddr_in s_ctl_peer;  // who sent the last command
static volatile bool s_have_peer;
static volatile int64_t s_last_frame_us;
static volatile uint32_t s_ctl_rx_bytes, s_ctl_replies, s_ctl_hb, s_ctl_cmds_sent, s_ctl_refused,
    s_ctl_tx_edges;
static ctl_hb_t s_last_hb;
static volatile bool s_have_hb;

static void pins_to_safe_inputs(void)
{
    // No pulls: the lines belong to the LyraT, this board only listens.
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << PIN_I2S_BCK) | (1ULL << PIN_I2S_WS) | (1ULL << PIN_I2S_DSDIN) |
                        (1ULL << PIN_I2S_ASDOUT) | (1ULL << PIN_UART_TX) | (1ULL << PIN_UART_RX),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
}

// The rule of this wiring (no series resistors): nothing wired to the LyraT may drive or pull. Read back from
// the registers, because that is what holds whatever any driver was asked to do.
static bool pins_check(void)
{
    static const uint8_t pins[] = {PIN_I2S_BCK, PIN_I2S_WS, PIN_I2S_DSDIN, PIN_I2S_ASDOUT, PIN_UART_TX, PIN_UART_RX};
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    uint32_t enabled = REG_READ(GPIO_ENABLE_REG);
    if (s_tx_on) enabled &= ~(1UL << PIN_UART_TX);
    xSemaphoreGive(s_tx_lock);
    bool ok = true;
    for (size_t i = 0; i < sizeof(pins); i++) {
        uint32_t mux = REG_READ(GPIO_PIN_MUX_REG[pins[i]]);
        if ((enabled & (1UL << pins[i])) || (mux & (FUN_PU | FUN_PD))) {
            ESP_LOGE(TAG, "pin %d not a bare input: enable=%08" PRIx32 " mux=%08" PRIx32, pins[i], enabled, mux);
            ok = false;
        }
    }
    return ok;
}

static bool IRAM_ATTR on_overflow(i2s_chan_handle_t handle, i2s_event_data_t *event, void *ctx)
{
    ((listener_t *)ctx)->overflows++;
    return false;
}

static esp_err_t listener_init(listener_t *l, i2s_port_t port, gpio_num_t din)
{
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(port, I2S_ROLE_SLAVE);
    chan.dma_desc_num = 8;
    chan.dma_frame_num = DMA_FRAMES;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan, NULL, &l->rx), TAG, "%s channel", l->name);

    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
#if S3_BUS_SLOT_BITS == 32
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
#else
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
#endif
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = PIN_I2S_BCK,
            .ws = PIN_I2S_WS,
            .dout = I2S_GPIO_UNUSED,
            .din = din,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(l->rx, &std), TAG, "%s std mode", l->name);
    i2s_event_callbacks_t callbacks = {.on_recv_q_ovf = on_overflow};
    ESP_RETURN_ON_ERROR(i2s_channel_register_event_callback(l->rx, &callbacks, l), TAG, "%s callback", l->name);
    return i2s_channel_enable(l->rx);
}

// One sender for every stream packet (call, mic, sent). sendto() of lwIP never waits for the Wi-Fi driver: when its TX
// buffers are taken it fails with ENOMEM, and before this the packet was gone (u1-audio-fix 001: 40 % of the call line
// and 33 % of senttap lost, the radio of this board carrying less than the PCM of both lines and stopping for hundreds
// of ms at times). Now the producers hand a copy of the packet to this task and go on at once; it sends in order and,
// on ENOMEM, waits a tick and tries the same packet again until it is TXQ_MAX_AGE_MS old. A packet is lost only when
// TXQ_BUDGET bytes already wait (coded packets: several seconds of both lines) or it got too old; both are send_fail.
#define TXQ_ITEMS        256
#define TXQ_BUDGET       (64 * 1024)
#define TXQ_MAX_AGE_MS   2000
#define TXQ_BYTES        (HEADER_BYTES + CTL_MAX_PAYLOAD)     // the largest packet: a senttap frame

typedef struct {
    int64_t at_us;
    volatile uint32_t *sent, *fail;
    uint16_t len, port;
    uint8_t data[];
} txq_item_t;

static QueueHandle_t s_txq;
static volatile uint32_t s_txq_bytes;      // waiting now
static volatile uint32_t s_txq_full, s_txq_old, s_txq_retries, s_txq_peak, s_txq_errno;

// Queues a copy of the packet; when it cannot wait, counts it as lost in *fail.
static void txq_send(const uint8_t *data, size_t len, uint16_t port, volatile uint32_t *sent, volatile uint32_t *fail)
{
    txq_item_t *it = NULL;
    if (s_txq && s_txq_bytes + len <= TXQ_BUDGET) it = malloc(sizeof(*it) + len);
    if (!it) {
        s_txq_full++;
        __atomic_fetch_add(fail, 1, __ATOMIC_RELAXED);
        return;
    }
    it->at_us = esp_timer_get_time();
    it->sent = sent;
    it->fail = fail;
    it->len = (uint16_t)len;
    it->port = port;
    memcpy(it->data, data, len);
    uint32_t bytes = __atomic_add_fetch(&s_txq_bytes, (uint32_t)len, __ATOMIC_RELAXED);
    if (xQueueSend(s_txq, &it, 0) != pdTRUE) {
        __atomic_sub_fetch(&s_txq_bytes, (uint32_t)len, __ATOMIC_RELAXED);
        free(it);
        s_txq_full++;
        __atomic_fetch_add(fail, 1, __ATOMIC_RELAXED);
        return;
    }
    if (bytes > s_txq_peak) s_txq_peak = bytes;
}

static void txq_task(void *arg)
{
    int sock = -1;
    for (;;) {
        txq_item_t *it;
        if (xQueueReceive(s_txq, &it, portMAX_DELAY) != pdTRUE) continue;
        if (sock < 0) sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        bool done = false;
        while (sock >= 0 && s_dest_ip) {
            struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(it->port)};
            to.sin_addr.s_addr = s_dest_ip;
            if (sendto(sock, it->data, it->len, MSG_DONTWAIT, (struct sockaddr *)&to, sizeof(to)) >= 0) {
                done = true;
                break;
            }
            int e = errno;
            s_txq_errno = (uint32_t)e;
            bool busy = e == ENOMEM || e == ENOBUFS || e == EAGAIN;
            if (!busy || esp_timer_get_time() - it->at_us >= TXQ_MAX_AGE_MS * 1000LL) {
                if (busy) s_txq_old++;
                break;
            }
            s_txq_retries++;
            vTaskDelay(1);
        }
        // The producers count their own losses into the same counters, from other tasks.
        __atomic_fetch_add(done ? it->sent : it->fail, 1, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&s_txq_bytes, (uint32_t)it->len, __ATOMIC_RELAXED);
        free(it);
    }
}

static esp_err_t txq_init(void)
{
    s_txq = xQueueCreate(TXQ_ITEMS, sizeof(txq_item_t *));
    if (!s_txq) return ESP_ERR_NO_MEM;
    // Below the I2S tasks (10) on their core: draining the DMA ring always comes first.
    return xTaskCreatePinnedToCore(txq_task, "udp_tx", 4096, NULL, 9, NULL, 1) == pdPASS ? ESP_OK : ESP_FAIL;
}

static void listener_send(listener_t *l, uint8_t *packet, int16_t *pcm, size_t samples, uint8_t *coded_buf)
{
    slot_sel_t slots = l->slots;
    bool coded = s_coded;
    size_t frames = samples / 2;
    size_t channels = slots == SLOT_LR ? 2 : 1;
    if (slots == SLOT_M) {
        for (size_t i = 0; i < frames; i++) {
            int32_t v = (int32_t)pcm[i * 2] + pcm[i * 2 + 1];
            pcm[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
    } else if (channels == 1) {
        for (size_t i = 0; i < frames; i++) pcm[i] = pcm[i * 2 + (slots == SLOT_R ? 1 : 0)];
    }
    uint32_t seq = l->seq++;
    uint32_t first = l->total_frames - frames;
    uint32_t overflows = l->overflows, send_fail = l->send_fail;
    packet[0] = 'S';
    packet[1] = '3';
    packet[2] = coded ? PACKET_CODED : PACKET_VERSION;
    packet[3] = l->stream;
    memcpy(packet + 4, &seq, 4);
    memcpy(packet + 8, &first, 4);
    memcpy(packet + 12, &s_boot_id, 2);
    packet[14] = (uint8_t)channels;
    packet[15] = (uint8_t)(frames / 8);
    memcpy(packet + 16, &overflows, 4);
    memcpy(packet + 20, &send_fail, 4);
    // Never block on the network: the DMA ring must keep being drained. The sender task takes it from here.
    if (coded) {
        memcpy(coded_buf, packet, HEADER_BYTES);
        size_t len = HEADER_BYTES;
        for (size_t c = 0; c < channels; c++) len += s3_codec_block(pcm + c, frames, channels, coded_buf + len);
        txq_send(coded_buf, len, l->port, &l->sent, &l->send_fail);
    } else {
        txq_send(packet, HEADER_BYTES + frames * channels * sizeof(int16_t), l->port, &l->sent, &l->send_fail);
    }
}

static void listener_task(void *arg)
{
    listener_t *l = arg;
    static const size_t bytes = DMA_FRAMES * 2 * sizeof(int16_t);
    uint8_t *packet = malloc(HEADER_BYTES + bytes);
    configASSERT(packet);
    int16_t *buf = (int16_t *)(packet + HEADER_BYTES);
    uint8_t *coded_buf = malloc(HEADER_BYTES + 2 * (1 + 2 * DMA_FRAMES));    // worst case: two raw blocks
    configASSERT(coded_buf);
#if S3_BUS_SLOT_BITS == 32
    int32_t *words = malloc(bytes * 2);
    configASSERT(words);
#endif
    for (;;) {
        size_t got = 0;
        // The timeout parameter is already in milliseconds.
#if S3_BUS_SLOT_BITS == 32
        esp_err_t err = i2s_channel_read(l->rx, words, bytes * 2, &got, READ_TIMEOUT_MS);
        got /= 2;
        for (size_t i = 0; i < got / sizeof(int16_t); i++) buf[i] = (int16_t)(words[i] >> 16);
#else
        esp_err_t err = i2s_channel_read(l->rx, buf, bytes, &got, READ_TIMEOUT_MS);
#endif
        if (err == ESP_ERR_TIMEOUT && got == 0) {
            l->timeouts++;
            continue;
        }
        int peak_l = l->peak_l, peak_r = l->peak_r;
        size_t samples = got / sizeof(int16_t);
        for (size_t i = 0; i + 1 < samples; i += 2) {
            int a = abs(buf[i]), b = abs(buf[i + 1]);
            if (a > peak_l) peak_l = a;
            if (b > peak_r) peak_r = b;
        }
        l->peak_l = peak_l;
        l->peak_r = peak_r;
        l->frames += samples / 2;
        l->total_frames += samples / 2;
        if (s_dest_ip && esp_timer_get_time() < s_lease_until_us) listener_send(l, packet, buf, samples & ~(size_t)1, coded_buf);
    }
}

static void ctl_tx_set(bool on)
{
    if (on == s_tx_on) return;
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    if (on) {
        uart_flush(CTL_UART);
        uart_set_pin(CTL_UART, PIN_UART_TX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
        s_tx_on = true;
    } else {
        uart_wait_tx_done(CTL_UART, pdMS_TO_TICKS(50));
        gpio_set_direction(PIN_UART_TX, GPIO_MODE_INPUT);
        s_tx_on = false;
    }
    s_ctl_tx_edges++;
    xSemaphoreGive(s_tx_lock);
    ESP_LOGI(TAG, "uart tx %s", on ? "on" : "off");
}

static void ctl_reply_to_pc(const ctl_parser_t *p)
{
    static char reply[32 + CTL_MAX_PAYLOAD];
    size_t len = ctl_frame_len(p);
    if (len == 0 || s_req_sock < 0 || !s_have_peer) return;
    const uint8_t *payload = ctl_frame_payload(p);
    int head = snprintf(reply, sizeof(reply), "UR %u %u\n", ctl_frame_seq(p), payload[0]);
    memcpy(reply + head, payload + 1, len - 1);
    xSemaphoreTake(s_peer_lock, portMAX_DELAY);
    struct sockaddr_in to = s_ctl_peer;
    xSemaphoreGive(s_peer_lock);
    sendto(s_req_sock, reply, head + len - 1, MSG_DONTWAIT, (struct sockaddr *)&to, sizeof(to));
    s_ctl_replies++;
}

// Goal 112: a CTL_T_SENT frame of the LyraT goes to the PC of the stream as it is, behind a header: "S3", version 1,
// stream 2, u32 sequence, u32 mic frame counter at its arrival (the clock of the up line), u16 boot id, u16 length.
static volatile uint32_t s_sent_rx, s_sent_udp, s_sent_fail;
static void sent_forward(const ctl_parser_t *p)
{
    static uint32_t seq;
    s_sent_rx++;
    if (!s_dest_ip || esp_timer_get_time() >= s_lease_until_us) return;
    uint16_t len = (uint16_t)ctl_frame_len(p);
    uint32_t n = seq++, at = s_mic.total_frames;
    static uint8_t packet[HEADER_BYTES + CTL_MAX_PAYLOAD];
    memset(packet, 0, 16);
    packet[0] = 'S';
    packet[1] = '3';
    packet[2] = PACKET_VERSION;
    packet[3] = 2;
    memcpy(packet + 4, &n, 4);
    memcpy(packet + 8, &at, 4);
    memcpy(packet + 12, &s_boot_id, 2);
    memcpy(packet + 14, &len, 2);
    memcpy(packet + 16, ctl_frame_payload(p), len);
    txq_send(packet, 16 + len, PORT_SENT, &s_sent_udp, &s_sent_fail);
}

static void ctl_on_frame(const ctl_parser_t *p)
{
    s_last_frame_us = esp_timer_get_time();
    uint8_t type = ctl_frame_type(p);
    if (type == CTL_T_REPLY) {
        ctl_reply_to_pc(p);
    } else if (type == CTL_T_HB) {
        s_ctl_hb++;
        if (ctl_frame_len(p) == sizeof(ctl_hb_t)) {
            memcpy(&s_last_hb, ctl_frame_payload(p), sizeof(s_last_hb));
            s_have_hb = true;
        }
        if (s_tx_on) {
            // The ack carries whether the LyraT sends its log, and at which level.
            uint8_t ctl[2];
            uint8_t frame[CTL_HEADER_BYTES + sizeof(ctl) + CTL_CRC_BYTES];
            size_t n = s3_log_lyrat_ctl(ctl);
            uart_write_bytes(CTL_UART, frame, ctl_frame_build(frame, CTL_T_HB_ACK, ctl_frame_seq(p), ctl, n));
        }
    } else if (type == CTL_T_LOG) {
        s3_log_relay(ctl_frame_payload(p), ctl_frame_len(p));
    } else if (type == CTL_T_OTA_ACK) {
        s3_ota_on_lyrat_reply(ctl_frame_payload(p), ctl_frame_len(p));
    } else if (type == CTL_T_SENT) {
        sent_forward(p);
    }
}

// Whatever comes in, the worst this task does is count it. The LyraT prints garbage on this line at its start.
static void ctl_uart_task(void *arg)
{
    static uint8_t chunk[256];
    for (;;) {
        int got = uart_read_bytes(CTL_UART, chunk, sizeof(chunk), 1);
        if (got > 0) {
            s_ctl_rx_bytes += (uint32_t)got;
            uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
            for (int i = 0; i < got; i++) {
                if (ctl_parser_feed(&s_ctl_parser, chunk[i], now)) ctl_on_frame(&s_ctl_parser);
            }
        }
        int mode = s_tx_mode;
        bool alive = s_last_frame_us && esp_timer_get_time() - s_last_frame_us < CTL_TX_RELEASE_MS * 1000LL;
        ctl_tx_set(mode == TX_MODE_ON || (mode == TX_MODE_AUTO && alive));
    }
}

static esp_err_t ctl_uart_init(void)
{
    uart_config_t cfg = {
        .baud_rate = CTL_BAUD_DEFAULT,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(uart_driver_install(CTL_UART, CTL_RX_RING, CTL_TX_RING, 0, NULL, 0), TAG, "uart driver");
    ESP_RETURN_ON_ERROR(uart_param_config(CTL_UART, &cfg), TAG, "uart config");
    // RX only for now. An unset TX stays away from the pin.
    ESP_RETURN_ON_ERROR(uart_set_pin(CTL_UART, UART_PIN_NO_CHANGE, PIN_UART_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE),
                        TAG, "uart pins");
    return ESP_OK;
}

bool s3_uart_tx_on(void) { return s_tx_on; }
int s3_uart_get_baud(void) { return s_ctl_baud; }
uint16_t s3_boot_id(void) { return s_boot_id; }

int s3_uart_set_baud(int baud)
{
    if (baud >= 1200 && baud <= 921600 && uart_set_baudrate(CTL_UART, (uint32_t)baud) == ESP_OK) s_ctl_baud = baud;
    return s_ctl_baud;
}

bool s3_uart_send(uint8_t type, const void *payload, size_t len)
{
    static uint16_t seq;
    uint8_t frame[CTL_MAX_FRAME];
    if (!s_tx_on || len > CTL_MAX_PAYLOAD) return false;
    size_t n = ctl_frame_build(frame, type, seq++, payload, len);
    // One write per frame: the driver's lock keeps frames of different tasks whole.
    return uart_write_bytes(CTL_UART, frame, n) == (int)n;
}

void s3_health(s3_health_t *h)
{
    h->eth_ok = s_eth_ok;
    h->got_ip = s_got_ip;
    h->i2s_call_ok = s_i2s_call_err == ESP_OK;
    h->i2s_mic_ok = s_i2s_mic_err == ESP_OK;
    h->uart_ok = s_uart_err == ESP_OK;
    h->call_frames = s_call.total_frames;
    h->mic_frames = s_mic.total_frames;
    h->uart_rx_bytes = s_ctl_rx_bytes;
    h->uart_frames = s_ctl_parser.frames;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int wifi_tx_power(void);
static esp_err_t wifi_set_tx_power(int qdbm);
static int wifi_off_for(int seconds);
static int wifi_info(char *out, size_t cap);

static void restart_now(void *arg)
{
    esp_restart();
}

static void restart_later(void)
{
    static esp_timer_handle_t timer;
    ESP_LOGW(TAG, "restart asked over the network, in %d ms", RESTART_DELAY_MS);
    if (!timer) {
        const esp_timer_create_args_t args = {.callback = restart_now, .name = "restart"};
        if (esp_timer_create(&args, &timer) != ESP_OK) esp_restart();
    }
    esp_timer_stop(timer);
    esp_timer_start_once(timer, RESTART_DELAY_MS * 1000ULL);
}

// U1 reset lines: inputs without pulls at rest, low only during a pulse. The timer callback releases EN, then IO0.
static esp_timer_handle_t s_u1_timer;
static volatile int s_u1_phase;        // 0 idle, 1 EN low, 2 EN released and IO0 still low (U1BOOT)
static volatile uint32_t s_u1_resets, s_u1_boots;

static void u1_pin_release(gpio_num_t pin)
{
    gpio_set_direction(pin, GPIO_MODE_INPUT);
    gpio_set_pull_mode(pin, GPIO_FLOATING);
}

static void u1_pin_low(gpio_num_t pin)
{
    gpio_set_level(pin, 0);            // the output latch first, so the pin never shows a high
    gpio_set_direction(pin, GPIO_MODE_INPUT_OUTPUT_OD);
    gpio_set_level(pin, 0);
}

static void u1_pins_init(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << PIN_U1_EN) | (1ULL << PIN_U1_IO0),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
}

static volatile bool s_u1_boot_mode;   // the running pulse is U1BOOT: IO0 stays low a while after EN

static void u1_timer_fire(void *arg)
{
    if (s_u1_phase == 1) {
        u1_pin_release(PIN_U1_EN);
        if (s_u1_boot_mode) {
            s_u1_phase = 2;            // U1 samples GPIO0 as EN rises; keep it low a little longer
            esp_timer_start_once(s_u1_timer, U1BOOT_HOLD_MS * 1000ULL);
            return;
        }
    }
    u1_pin_release(PIN_U1_IO0);        // a no-op after U1RST: IO0 was never driven
    s_u1_phase = 0;
}

// Starts a pulse; 0 started, 1 one is running, 2 bad value or no timer.
static int u1_pulse(int ms, bool boot)
{
    if (ms < U1RST_MS_MIN || ms > U1RST_MS_MAX) return 2;
    if (!s_u1_timer) {
        const esp_timer_create_args_t args = {.callback = u1_timer_fire, .name = "u1rst"};
        if (esp_timer_create(&args, &s_u1_timer) != ESP_OK) return 2;
    }
    if (s_u1_phase != 0) return 1;
    s_u1_boot_mode = boot;
    s_u1_phase = 1;
    if (boot) {
        u1_pin_low(PIN_U1_IO0);
        s_u1_boots++;
    } else {
        s_u1_resets++;
    }
    u1_pin_low(PIN_U1_EN);
    esp_timer_start_once(s_u1_timer, ms * 1000ULL);
    ESP_LOGW(TAG, "%s: U1 EN low for %d ms", boot ? "U1BOOT" : "U1RST", ms);
    return 0;
}

static bool ctl_request(char *text, int n, const struct sockaddr_in *from, socklen_t from_len, int sock)
{
    static char reply[640];    // UQ is the longest, about 530 with the goal 112 and 007 counters
    static uint8_t frame[CTL_MAX_FRAME];
    int len = -1;
    if (strncmp(text, "UC ", 3) == 0) {
        char *end = NULL;
        unsigned long seq = strtoul(text + 3, &end, 10);
        if (end == text + 3 || *end != ' ' || seq > 0xFFFF) {
            len = snprintf(reply, sizeof(reply), "UR 0 %d\nbad request", CTL_ST_BAD);
        } else if (!s_tx_on) {
            s_ctl_refused++;
            len = snprintf(reply, sizeof(reply), "UR %lu %d\nno_tx", seq, CTL_ST_NO_TX);
        } else {
            size_t size = strlen(end + 1);
            if (size > CTL_MAX_PAYLOAD) size = CTL_MAX_PAYLOAD;
            xSemaphoreTake(s_peer_lock, portMAX_DELAY);
            s_ctl_peer = *from;
            xSemaphoreGive(s_peer_lock);
            s_have_peer = true;
            uart_write_bytes(CTL_UART, frame, ctl_frame_build(frame, CTL_T_CMD, (uint16_t)seq, end + 1, size));
            s_ctl_cmds_sent++;
            return true;        // the answer comes with the LyraT's reply
        }
    } else if (strncmp(text, "UW ", 3) == 0) {
        int bytes = 0;
        for (const char *h = text + 3; h + 1 < text + n && bytes < (int)sizeof(frame); h += 2) {
            int a = hex_value(h[0]), b = hex_value(h[1]);
            if (a < 0 || b < 0) break;
            frame[bytes++] = (uint8_t)(a * 16 + b);
        }
        if (s_tx_on) uart_write_bytes(CTL_UART, frame, bytes);
        else bytes = -1;
        len = snprintf(reply, sizeof(reply), "UW %d", bytes);
    } else if (strncmp(text, "UT ", 3) == 0) {
        if (text[3] == '0') s_tx_mode = TX_MODE_OFF;
        else if (text[3] == '1') s_tx_mode = TX_MODE_ON;
        else if (text[3] == 'A') s_tx_mode = TX_MODE_AUTO;
        len = snprintf(reply, sizeof(reply), "UT %d", s_tx_mode);
    } else if (strncmp(text, "UB ", 3) == 0) {
        len = snprintf(reply, sizeof(reply), "UB %d", s3_uart_set_baud(atoi(text + 3)));
    } else if (strncmp(text, "UX ", 3) == 0) {
        unsigned long boot = strtoul(text + 3, NULL, 10);
        bool now = boot == s_boot_id;
        len = snprintf(reply, sizeof(reply), "UX %lu %d", boot, now);
        if (now) restart_later();
    } else if (strcmp(text, "UP") == 0 || strncmp(text, "UP ", 3) == 0) {
        esp_err_t err = ESP_OK;
        if (text[2] == ' ') err = wifi_set_tx_power(atoi(text + 3));
        len = snprintf(reply, sizeof(reply), "UP %d %d", wifi_tx_power(), (int)err);
    } else if (strncmp(text, "UO ", 3) == 0) {
        int seconds = atoi(text + 3);
        len = snprintf(reply, sizeof(reply), "UO %d %d", seconds, wifi_off_for(seconds));
    } else if (strcmp(text, "U1RST") == 0 || strncmp(text, "U1RST ", 6) == 0) {
        int ms = text[5] == ' ' ? atoi(text + 6) : U1RST_MS_DEFAULT;
        len = snprintf(reply, sizeof(reply), "U1RST %d %d", ms, u1_pulse(ms, false));
    } else if (strcmp(text, "U1BOOT") == 0) {
        len = snprintf(reply, sizeof(reply), "U1BOOT %d %d", U1RST_MS_DEFAULT, u1_pulse(U1RST_MS_DEFAULT, true));
    } else if (strcmp(text, "UI") == 0) {
        len = wifi_info(reply, sizeof(reply));
    } else if (strcmp(text, "UQ") == 0) {
        int64_t now = esp_timer_get_time();
        len = snprintf(reply, sizeof(reply),
            "{\"fw\":\"s3tap\",\"boot\":%u,\"up_ms\":%lld,\"pins_ok\":%d,\"tx_mode\":%d,\"tx_on\":%d,\"tx_edges\":%" PRIu32
            ",\"baud\":%d,\"rx_level\":%d,\"tx_level\":%d,\"rx_bytes\":%" PRIu32 ",\"frames\":%" PRIu32 ",\"bad_hdr\":%" PRIu32
            ",\"bad_crc\":%" PRIu32 ",\"trunc\":%" PRIu32 ",\"noise\":%" PRIu32 ",\"replies\":%" PRIu32 ",\"sent\":%" PRIu32
            ",\"refused\":%" PRIu32 ",\"hb\":%" PRIu32 ",\"last_frame_ms\":%lld,\"lyrat_up_s\":%" PRId64 ",\"lyrat_flags\":%d,\"sent_rx\":%" PRIu32 ",\"sent_udp\":%" PRIu32 ",\"sent_fail\":%" PRIu32
            ",\"u1rst\":%" PRIu32 ",\"u1boot\":%" PRIu32 ",\"u1_en\":%d,\"u1_io0\":%d}",
            s_boot_id, now / 1000, s_pins_ok, s_tx_mode, s_tx_on, s_ctl_tx_edges, s_ctl_baud, gpio_get_level(PIN_UART_RX),
            gpio_get_level(PIN_UART_TX), s_ctl_rx_bytes, s_ctl_parser.frames, s_ctl_parser.bad_header, s_ctl_parser.bad_crc,
            s_ctl_parser.truncated, s_ctl_parser.noise, s_ctl_replies, s_ctl_cmds_sent, s_ctl_refused, s_ctl_hb,
            s_last_frame_us ? (now - s_last_frame_us) / 1000 : -1LL, s_have_hb ? (int64_t)s_last_hb.up_s : -1LL,
            s_have_hb ? s_last_hb.flags : -1, s_sent_rx, s_sent_udp, s_sent_fail, s_u1_resets, s_u1_boots,
            gpio_get_level(PIN_U1_EN), gpio_get_level(PIN_U1_IO0));
    } else {
        return false;
    }
    if (len > 0) sendto(sock, reply, len, MSG_DONTWAIT, (const struct sockaddr *)from, from_len);
    return true;
}

static bool parse_slots(const char *text, slot_sel_t *out)
{
    if (strcmp(text, "L") == 0) *out = SLOT_L;
    else if (strcmp(text, "R") == 0) *out = SLOT_R;
    else if (strcmp(text, "LR") == 0) *out = SLOT_LR;
    else if (strcmp(text, "M") == 0) *out = SLOT_M;
    else return false;
    return true;
}

static void request_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    configASSERT(sock >= 0);
    struct sockaddr_in me = {.sin_family = AF_INET, .sin_port = htons(PORT_REQUEST), .sin_addr.s_addr = htonl(INADDR_ANY)};
    int bound = bind(sock, (struct sockaddr *)&me, sizeof(me));
    configASSERT(bound == 0);
    s_req_sock = sock;
    static char text[1472];
    char reply[420];
    for (;;) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int n = recvfrom(sock, text, sizeof(text) - 1, 0, (struct sockaddr *)&from, &from_len);
        if (n <= 0) continue;
        text[n] = 0;
        if (ctl_request(text, n, &from, from_len, sock)) continue;
        char word[8] = {0}, call[4] = {0}, mic[4] = {0}, codec[4] = {0};
        int fields = sscanf(text, "%7s %3s %3s %3s", word, call, mic, codec);
        bool ok = false;
        if (strcmp(word, "TAP0") == 0) {
            s_dest_ip = 0;
            ok = true;
        } else if (strcmp(word, "TAP1") == 0) {
            slot_sel_t a = SLOT_LR, b = SLOT_LR;
            ok = fields != 2 && (fields == 1 || (parse_slots(call, &a) && parse_slots(mic, &b))) &&
                 (fields < 4 || strcmp(codec, "Z") == 0);
            if (ok) {
                s_coded = fields == 4;
                if (s_dest_ip != from.sin_addr.s_addr) ESP_LOGI(TAG, "stream to %s", inet_ntoa(from.sin_addr));
                s_call.slots = a;
                s_mic.slots = b;
                s_lease_until_us = esp_timer_get_time() + LEASE_MS * 1000LL;
                s_dest_ip = from.sin_addr.s_addr;
            }
        } else {
            continue;   // not addressed to this board
        }
        int len = snprintf(reply, sizeof(reply),
            "{\"fw\":\"s3tap\",\"ok\":%d,\"boot\":%u,\"up_ms\":%lld,\"pins_ok\":%d,\"codec\":%d,"
            "\"call\":{\"frames\":%" PRIu32 ",\"sent\":%" PRIu32 ",\"send_fail\":%" PRIu32 ",\"ovf\":%" PRIu32 ",\"timeouts\":%" PRIu32 "},"
            "\"mic\":{\"frames\":%" PRIu32 ",\"sent\":%" PRIu32 ",\"send_fail\":%" PRIu32 ",\"ovf\":%" PRIu32 ",\"timeouts\":%" PRIu32 "}}",
            ok, s_boot_id, esp_timer_get_time() / 1000, s_pins_ok, s_coded,
            s_call.total_frames, s_call.sent, s_call.send_fail, s_call.overflows, s_call.timeouts,
            s_mic.total_frames, s_mic.sent, s_mic.send_fail, s_mic.overflows, s_mic.timeouts);
        sendto(sock, reply, len, MSG_DONTWAIT, (struct sockaddr *)&from, from_len);
    }
}

#if S3_NET_ETH

static void on_eth_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == ETHERNET_EVENT_CONNECTED) {
        s_link_up = true;
        ESP_LOGI(TAG, "ethernet link up");
    } else if (id == ETHERNET_EVENT_DISCONNECTED) {
        s_link_up = false;
        s_got_ip = false;
        strcpy(s_ip, "-");
        ESP_LOGW(TAG, "ethernet link down");
    }
}

static void on_got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    const ip_event_got_ip_t *e = data;
    snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&e->ip_info.ip));
    s_got_ip = true;
    ESP_LOGI(TAG, "ethernet ip %s", s_ip);
}

static esp_err_t net_init(void)
{
    ESP_RETURN_ON_ERROR(gpio_install_isr_service(0), TAG, "isr service");

    spi_bus_config_t bus = {
        .miso_io_num = PIN_ETH_MISO,
        .mosi_io_num = PIN_ETH_MOSI,
        .sclk_io_num = PIN_ETH_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "spi bus");

    spi_device_interface_config_t dev = {
        .mode = 0,
        .clock_speed_hz = 20 * 1000 * 1000,
        .spics_io_num = PIN_ETH_CS,
        .queue_size = 20,
    };
    eth_w5500_config_t w5500 = ETH_W5500_DEFAULT_CONFIG(SPI2_HOST, &dev);
    w5500.int_gpio_num = PIN_ETH_INT;

    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.reset_gpio_num = PIN_ETH_RST;

    esp_eth_mac_t *mac = esp_eth_mac_new_w5500(&w5500, &mac_cfg);
    esp_eth_phy_t *phy = esp_eth_phy_new_w5500(&phy_cfg);
    ESP_RETURN_ON_FALSE(mac && phy, ESP_FAIL, TAG, "w5500 driver objects");

    esp_eth_config_t cfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t eth = NULL;
    ESP_RETURN_ON_ERROR(esp_eth_driver_install(&cfg, &eth), TAG, "driver install, is the W5500 responding?");

    // The W5500 has no MAC address of its own.
    uint8_t addr[6];
    ESP_RETURN_ON_ERROR(esp_read_mac(addr, ESP_MAC_ETH), TAG, "read mac");
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth, ETH_CMD_S_MAC_ADDR, addr), TAG, "set mac");

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop");
    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *netif = esp_netif_new(&netif_cfg);
    ESP_RETURN_ON_FALSE(netif, ESP_FAIL, TAG, "netif new");
    ESP_RETURN_ON_ERROR(esp_netif_attach(netif, esp_eth_new_netif_glue(eth)), TAG, "netif attach");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_eth_event, NULL), TAG, "eth events");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_got_ip, NULL), TAG, "ip events");
    return esp_eth_start(eth);
}

static int wifi_rssi(void) { return 0; }
static int wifi_tx_power(void) { return -1; }
static esp_err_t wifi_set_tx_power(int qdbm) { (void)qdbm; return ESP_ERR_NOT_SUPPORTED; }
static int wifi_off_for(int seconds) { (void)seconds; return 3; }
static int wifi_info(char *out, size_t cap) { return snprintf(out, cap, "{\"net\":\"eth\"}"); }

#else

// Each failed attempt scans every channel at full power next to the LyraT's Bluetooth. With the access point gone (router
// off) that went on without a break; now the first attempts are at once, then one every WIFI_RETRY_MS. Goal 094 #003.
#define WIFI_RETRY_AT_ONCE  3
#define WIFI_RETRY_MS       5000

static esp_timer_handle_t s_wifi_retry;
static uint32_t s_wifi_fails;           // attempts in a row without an IP; only the event task touches it
static volatile bool s_wifi_off;        // "UO": stopped on purpose, no reconnect attempts until the timer starts it
static int s_wifi_cap_qdbm = WIFI_MAX_TX_QDBM;   // the cap to apply again after each start, 0 = driver default

static void wifi_retry_now(void *arg)
{
    esp_err_t err = esp_wifi_connect();
    // No attempt started means no event will come either: try again later rather than never.
    if (err != ESP_OK && esp_timer_start_once(s_wifi_retry, WIFI_RETRY_MS * 1000ULL) != ESP_OK) {
        ESP_LOGE(TAG, "wifi retry: %s", esp_err_to_name(err));
    }
}

static void wifi_retry(void)
{
    if (++s_wifi_fails <= WIFI_RETRY_AT_ONCE || !s_wifi_retry) {
        esp_wifi_connect();
    } else {
        esp_timer_stop(s_wifi_retry);
        esp_timer_start_once(s_wifi_retry, WIFI_RETRY_MS * 1000ULL);
    }
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        // After a stop ("UO") the driver starts with its defaults: no power save and the cap as before.
        esp_wifi_set_ps(WIFI_PS_NONE);
        if (s_wifi_cap_qdbm) esp_wifi_set_max_tx_power((int8_t)s_wifi_cap_qdbm);
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        s_link_up = true;
        ESP_LOGI(TAG, "wifi associated");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = data;
        if (s_link_up || s_got_ip) ESP_LOGW(TAG, "wifi lost (reason %d), reconnecting", d ? d->reason : -1);
        if (s_wifi_fails == WIFI_RETRY_AT_ONCE) {
            ESP_LOGW(TAG, "wifi: no network (reason %d), next attempts every %d ms", d ? d->reason : -1, WIFI_RETRY_MS);
        }
        s_link_up = false;
        s_got_ip = false;
        strcpy(s_ip, "-");
        if (!s_wifi_off) wifi_retry();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&e->ip_info.ip));
        s_got_ip = true;
        s_wifi_fails = 0;
        ESP_LOGI(TAG, "wifi ip %s", s_ip);
    }
}

static esp_err_t net_init(void)
{
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop");
    ESP_RETURN_ON_FALSE(WIFI_SSID[0], ESP_ERR_NOT_FOUND, TAG, "no WIFI_SSID in main/ota_secrets.h");
    const esp_timer_create_args_t retry = {.callback = wifi_retry_now, .name = "wifi_retry"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&retry, &s_wifi_retry), TAG, "retry timer");
    ESP_RETURN_ON_FALSE(esp_netif_create_default_wifi_sta(), ESP_FAIL, TAG, "netif new");
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "wifi init");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL), TAG, "wifi events");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL), TAG, "ip events");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "storage");   // the password stays out of nvs
    wifi_config_t cfg = {0};
    snprintf((char *)cfg.sta.ssid, sizeof(cfg.sta.ssid), "%s", WIFI_SSID);
    snprintf((char *)cfg.sta.password, sizeof(cfg.sta.password), "%s", WIFI_PASS);
    cfg.sta.threshold.authmode = WIFI_PASS[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &cfg), TAG, "config");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start");
    // No power save: the requests, the UART relay and the update come from the PC at any time, and a dozing radio holds
    // them until the next beacon. Only receiving is added; what we send does not change.
    esp_wifi_set_ps(WIFI_PS_NONE);
    if (WIFI_MAX_TX_QDBM) {
        esp_err_t p = esp_wifi_set_max_tx_power(WIFI_MAX_TX_QDBM);
        if (p != ESP_OK) ESP_LOGW(TAG, "tx power %d: %s", WIFI_MAX_TX_QDBM, esp_err_to_name(p));
    }
    return ESP_OK;
}

static int wifi_rssi(void)
{
    wifi_ap_record_t ap;
    return s_got_ip && esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

// The cap the driver holds now, in 0.25 dBm; -1 when it cannot be read (Wi-Fi not started).
static int wifi_tx_power(void)
{
    int8_t q = 0;
    return esp_wifi_get_max_tx_power(&q) == ESP_OK ? q : -1;
}

// A new cap while running, for the experiments of goal 091 with the LyraT's Bluetooth; gone at the next start.
static esp_err_t wifi_set_tx_power(int qdbm)
{
    if (qdbm < 8 || qdbm > 84) return ESP_ERR_INVALID_ARG;
    esp_err_t err = esp_wifi_set_max_tx_power((int8_t)qdbm);
    if (err == ESP_OK) s_wifi_cap_qdbm = qdbm;
    ESP_LOGI(TAG, "tx power cap %d: %s, now %d", qdbm, esp_err_to_name(err), wifi_tx_power());
    return err;
}

// u1-audio-fix 001: what the radio runs at, for the throughput of the streams. "UI": JSON of the access point's channel,
// its second channel, our bandwidth and protocols, the PHY modes it offers, the RSSI.
static int wifi_info(char *out, size_t cap)
{
    wifi_ap_record_t ap = {0};
    wifi_bandwidth_t bw = 0;
    uint8_t proto = 0;
    esp_err_t e = esp_wifi_sta_get_ap_info(&ap);
    esp_wifi_get_bandwidth(WIFI_IF_STA, &bw);
    esp_wifi_get_protocol(WIFI_IF_STA, &proto);
    return snprintf(out, cap,
                    "{\"ap\":%d,\"ch\":%u,\"second\":%d,\"bw\":%d,\"proto\":%u,\"ap_b\":%u,\"ap_g\":%u,\"ap_n\":%u,"
                    "\"rssi\":%d,\"auth\":%d}",
                    e == ESP_OK, ap.primary, (int)ap.second, (int)bw, proto, ap.phy_11b, ap.phy_11g, ap.phy_11n, ap.rssi,
                    (int)ap.authmode);
}

static volatile bool s_wifi_off_busy;
static esp_timer_handle_t s_wifi_off_guard;

// Goal 100 #001: a "UO" must never leave the board off the network. The guard is an esp_timer of its own, armed with
// the command for <s> + UO_GUARD_S seconds; when it fires without an IP (the start failed, the task never woke, the
// AP was not found) the board restarts, which brings the Wi-Fi up through the normal boot.
#define UO_GUARD_S  90

static void wifi_off_guard_fire(void *arg)
{
    if (s_got_ip && !s_wifi_off) return;
    ESP_LOGE(TAG, "wifi still off %d s after the planned return, restarting", UO_GUARD_S);
    esp_restart();
}

// One short task per "UO": stop and start block until the Wi-Fi task has done them, which the esp_timer task should
// not wait for. The radio comes back by itself, nothing waits for the PC.
static void wifi_off_task(void *arg)
{
    int seconds = (int)(intptr_t)arg;
    vTaskDelay(pdMS_TO_TICKS(300));         // the reply leaves first
    s_wifi_off = true;
    if (s_wifi_retry) esp_timer_stop(s_wifi_retry);
    esp_err_t err = esp_wifi_stop();
    ESP_LOGW(TAG, "wifi off for %d s: %s", seconds, esp_err_to_name(err));
    vTaskDelay(pdMS_TO_TICKS(seconds * 1000));
    s_wifi_off = false;
    s_wifi_fails = 0;
    err = esp_wifi_start();                 // STA_START sets power save and the cap, then connects
    ESP_LOGW(TAG, "wifi on again after %d s off: %s", seconds, esp_err_to_name(err));
    s_wifi_off_busy = false;
    vTaskDelete(NULL);
}

static int wifi_off_for(int seconds)
{
    if (seconds < 1 || seconds > 300) return 1;
    if (s_wifi_off_busy) return 2;
    if (!s_wifi_off_guard) {
        const esp_timer_create_args_t args = {.callback = wifi_off_guard_fire, .name = "uo_guard"};
        if (esp_timer_create(&args, &s_wifi_off_guard) != ESP_OK) return 1;   // no guard, no "UO"
    }
    s_wifi_off_busy = true;
    esp_timer_stop(s_wifi_off_guard);
    esp_timer_start_once(s_wifi_off_guard, (uint64_t)(seconds + UO_GUARD_S) * 1000000ULL);
    if (xTaskCreate(wifi_off_task, "wifi_off", 4096, (void *)(intptr_t)seconds, 5, NULL) != pdPASS) {
        s_wifi_off_busy = false;
        return 1;
    }
    return 0;
}

#endif

static int report(listener_t *l, uint32_t dt_ms, char *out, size_t cap)
{
    uint32_t frames = l->frames;
    l->frames = 0;
    int peak_l = l->peak_l, peak_r = l->peak_r;
    l->peak_l = 0;
    l->peak_r = 0;
    return snprintf(out, cap, " %s rate=%" PRIu32 " peak=%d/%d", l->name, frames * 1000 / dt_ms, peak_l, peak_r);
}

void app_main(void)
{
    s_tx_lock = xSemaphoreCreateMutex();
    s_peer_lock = xSemaphoreCreateMutex();
    configASSERT(s_tx_lock && s_peer_lock);
    pins_to_safe_inputs();
    u1_pins_init();
    s_boot_id = (uint16_t)esp_random();
    s3_log_init(s_boot_id);     // from here every log line also waits in the ring for the PC

    esp_err_t nvs = nvs_flash_init();
    if (nvs == ESP_ERR_NVS_NO_FREE_PAGES || nvs == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs = nvs_flash_init();
    }
    if (nvs != ESP_OK) ESP_LOGE(TAG, "nvs: %s", esp_err_to_name(nvs));

    esp_err_t q = txq_init();
    if (q != ESP_OK) ESP_LOGE(TAG, "udp sender: %s, every stream packet is lost", esp_err_to_name(q));
    esp_err_t a = listener_init(&s_call, I2S_NUM_0, PIN_I2S_DSDIN);
    esp_err_t b = listener_init(&s_mic, I2S_NUM_1, PIN_I2S_ASDOUT);
    s_i2s_call_err = a;
    s_i2s_mic_err = b;
    if (a == ESP_OK) xTaskCreatePinnedToCore(listener_task, "i2s_call", 6144, &s_call, 10, NULL, 1);
    if (b == ESP_OK) xTaskCreatePinnedToCore(listener_task, "i2s_mic", 6144, &s_mic, 10, NULL, 1);

    esp_err_t e = net_init();
    s_eth_ok = (e == ESP_OK);   // the network driver, Wi-Fi or Ethernet; the name stays for the tools
    if (!s_eth_ok) ESP_LOGE(TAG, "network init failed: %s", esp_err_to_name(e));

    esp_err_t u = ctl_uart_init();
    s_uart_err = u;
    if (u != ESP_OK) ESP_LOGE(TAG, "uart init failed: %s", esp_err_to_name(u));
    s_pins_ok = pins_check();
    if (s_eth_ok) xTaskCreatePinnedToCore(request_task, "tap_req", 4096, NULL, 5, NULL, 0);
    if (u == ESP_OK) xTaskCreatePinnedToCore(ctl_uart_task, "ctl_uart", 4096, NULL, 5, NULL, 0);
    // The self-test runs without the network too: a new image without the network must roll back.
    s3_ota_start(s_eth_ok);
    if (s_eth_ok) s3_log_start();

    const esp_app_desc_t *app = esp_app_get_description();
    s3_log_line("s3eth stage3 i2s0=%s i2s1=%s eth=%s uart=%s pins_ok=%d ver=%s", esp_err_to_name(a),
                esp_err_to_name(b), esp_err_to_name(e), esp_err_to_name(u), s_pins_ok, app->version);

    int64_t last = esp_timer_get_time();
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(STATUS_MS));
        int64_t now = esp_timer_get_time();
        uint32_t dt_ms = (uint32_t)((now - last) / 1000);
        last = now;
        // The same text as before on the console (s3.py parse_stat), new fields only at the end; it also goes to the log.
        static char line[512];
        int n = snprintf(line, sizeof(line), "stat up=%" PRIu32 " eth=%s link=%d ip=%s", (uint32_t)(now / 1000000),
                         s_eth_ok ? "ok" : "fail", s_link_up, s_ip);
        n += report(&s_call, dt_ms, line + n, sizeof(line) - n);
        n += report(&s_mic, dt_ms, line + n, sizeof(line) - n);
        s_pins_ok = pins_check();
        bool streaming = s_dest_ip && now < s_lease_until_us;
        snprintf(line + n, sizeof(line) - n,
                 " timeouts=%" PRIu32 "/%" PRIu32 " ovf=%" PRIu32 "/%" PRIu32 " send_fail=%" PRIu32 "/%" PRIu32
                 " sent=%" PRIu32 "/%" PRIu32 " streaming=%d pins_ok=%d uart tx=%d rx=%" PRIu32 " frames=%" PRIu32
                 " bad=%" PRIu32 "/%" PRIu32 " lrelay_lost=%" PRIu32 " selftest=%s net=%s rssi=%d txp=%d"
                 " txq=%" PRIu32 "/%d retry=%" PRIu32 " full=%" PRIu32 " old=%" PRIu32 " errno=%" PRIu32 " sentudp=%" PRIu32 "/%" PRIu32,
                 s_call.timeouts, s_mic.timeouts, s_call.overflows, s_mic.overflows, s_call.send_fail, s_mic.send_fail,
                 s_call.sent, s_mic.sent, streaming, s_pins_ok, s_tx_on, s_ctl_rx_bytes, s_ctl_parser.frames,
                 s_ctl_parser.bad_header, s_ctl_parser.bad_crc, s3_log_relay_lost(), s3_ota_selftest_name(),
                 S3_NET_ETH ? "eth" : "wifi", wifi_rssi(), wifi_tx_power(), s_txq_peak, TXQ_BUDGET, s_txq_retries,
                 s_txq_full, s_txq_old, s_txq_errno, s_sent_udp, s_sent_fail);
        s_txq_peak = 0;
        s3_log_line("%s", line);
    }
}
