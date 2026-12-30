/* SPDX-License-Identifier: Apache-2.0
 * Classic Bluetooth A2DP Source audio bridge for Kanti Tiny (24 kHz mono -> 44.1 kHz stereo). */
#include "bt_audio.h"
#include "bt_a2dp_source.h"
#include "radio_config.h"

#include <stdatomic.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "bt_audio";

#define BT_SRC_RATE_HZ     24000u
#define BT_DST_RATE_HZ     44100u
#define BT_STEP_Q16        ((uint32_t)(((uint64_t)BT_SRC_RATE_HZ << 16) / BT_DST_RATE_HZ)) /* ~35666 */
#define BT_RING_SAMPLES    (131072u)  /* 256 KB mono @ 24 kHz (~5.46 s), power of two */
#define BT_RING_MASK       (BT_RING_SAMPLES - 1u)
#define BT_PREBUF_SAMPLES  (2880u)    /* 120 ms @ 24 kHz */
#define BT_FADE_SAMPLES    (240u)     /* 10 ms tail fade-out */

static int16_t *s_ring = NULL;
static atomic_size_t s_rd = 0;
static atomic_size_t s_wr = 0;
static atomic_uint s_vol_q15 = 0;
static atomic_uint s_underruns = 0;
static atomic_bool s_playing = false;
static atomic_bool s_flushing = false;

static uint32_t s_phase_q16 = 0;
static int16_t s_prev_sample = 0;
static int32_t s_cur_gain = 0;

static uint32_t pct_to_q15(uint8_t pct) {
    if (pct > 100) pct = 100;
    return ((uint32_t)pct * 32768u + 50u) / 100u;
}

void bt_audio_set_volume(uint8_t pct) {
    if (pct > 100) pct = 100;
    s_tts_bt_vol_pct(1, pct);
    atomic_store_explicit(&s_vol_q15, pct_to_q15(pct), memory_order_relaxed);
    bt_a2dp_set_volume(pct);
}

uint8_t bt_audio_get_volume(void) {
    return s_tts_bt_vol_pct(0, 0);
}

uint32_t bt_audio_underruns(void) {
    return atomic_load_explicit(&s_underruns, memory_order_relaxed);
}

void bt_audio_reset_stats(void) {
    atomic_store_explicit(&s_underruns, 0, memory_order_relaxed);
}

bool bt_audio_is_connected(void) {
    bt_a2dp_status_t st;
    bt_a2dp_get_status(&st);
    return st.connected;
}

/* Lock-free SPSC push from kt_sink (runs on Core 1 under KT_DUAL). */
void bt_audio_sink(const int16_t *pcm, int n, void *user) {
    (void)user;
    if (!s_ring || !pcm || n <= 0) return;

    size_t wr = atomic_load_explicit(&s_wr, memory_order_relaxed);
    size_t i = 0;
    const size_t total = (size_t)n;
    while (i < total) {
        const size_t rd = atomic_load_explicit(&s_rd, memory_order_acquire);
        const size_t free_slots = (BT_RING_SAMPLES - 1u) - (wr - rd);
        if (free_slots == 0) {
            vTaskDelay(1);
            continue;
        }
        size_t chunk = total - i;
        if (chunk > free_slots) chunk = free_slots;

        const size_t pos = wr & BT_RING_MASK;
        size_t first = BT_RING_SAMPLES - pos;
        if (first > chunk) first = chunk;
        memcpy(s_ring + pos, pcm + i, first * sizeof(int16_t));
        if (chunk > first) {
            memcpy(s_ring, pcm + i + first, (chunk - first) * sizeof(int16_t));
        }

        wr += chunk;
        i += chunk;
        atomic_store_explicit(&s_wr, wr, memory_order_release);
    }
}

void bt_audio_drain(uint32_t timeout_ms) {
    atomic_store_explicit(&s_flushing, true, memory_order_release);
    const TickType_t start = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(timeout_ms);
    for (;;) {
        const size_t wr = atomic_load_explicit(&s_wr, memory_order_acquire);
        const size_t rd = atomic_load_explicit(&s_rd, memory_order_acquire);
        if (wr == rd) {
            vTaskDelay(pdMS_TO_TICKS(120)); /* let SBC pipeline flush clean silence */
            atomic_store_explicit(&s_playing, false, memory_order_release);
            atomic_store_explicit(&s_flushing, false, memory_order_release);
            s_prev_sample = 0;
            s_phase_q16 = 0;
            return;
        }
        if ((xTaskGetTickCount() - start) >= limit) {
            ESP_LOGW(TAG, "BT drain timeout (%u ms), %u samples left",
                     (unsigned)timeout_ms, (unsigned)(wr - rd));
            atomic_store_explicit(&s_playing, false, memory_order_release);
            atomic_store_explicit(&s_flushing, false, memory_order_release);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* Bluedroid A2DP Source callback (Core 0): outputs 44.1 kHz 16-bit stereo PCM. */
static int32_t bt_pcm_cb(uint8_t *data, int32_t len) {
    if (!data || len <= 0) return 0;
    int16_t *out = (int16_t *)data;
    const int32_t frames = len / 4; /* 2 ch * 2 bytes */
    if (!s_ring) {
        memset(data, 0, (size_t)len);
        return len;
    }

    const size_t wr = atomic_load_explicit(&s_wr, memory_order_acquire);
    size_t rd = atomic_load_explicit(&s_rd, memory_order_relaxed);
    const size_t avail = wr - rd;
    bool playing = atomic_load_explicit(&s_playing, memory_order_acquire);
    const bool flushing = atomic_load_explicit(&s_flushing, memory_order_acquire);
    const int32_t target_gain = (int32_t)atomic_load_explicit(&s_vol_q15, memory_order_relaxed);

    if (!playing && avail > 0 && (avail >= BT_PREBUF_SAMPLES || flushing)) {
        playing = true;
        atomic_store_explicit(&s_playing, true, memory_order_release);
    }

    if (!playing || avail == 0) {
        if (playing && avail == 0 && !flushing) {
            atomic_fetch_add_explicit(&s_underruns, 1, memory_order_relaxed);
        }
        memset(data, 0, (size_t)len);
        return len;
    }

    for (int32_t f = 0; f < frames; f++) {
        while (s_phase_q16 >= 65536u) {
            s_phase_q16 -= 65536u;
            if (rd != wr) {
                s_prev_sample = s_ring[rd & BT_RING_MASK];
                rd++;
            } else {
                s_prev_sample = 0;
            }
        }
        const int16_t next = (rd != wr) ? s_ring[rd & BT_RING_MASK] : s_prev_sample;
        const int32_t frac = (int32_t)s_phase_q16;
        int32_t interp = s_prev_sample + (((int32_t)(next - s_prev_sample) * frac) >> 16);

        if (s_cur_gain < target_gain) s_cur_gain += (target_gain - s_cur_gain + 63) >> 6;
        else if (s_cur_gain > target_gain) s_cur_gain -= (s_cur_gain - target_gain + 63) >> 6;
        interp = (interp * s_cur_gain) >> 15;

        if (flushing) {
            const size_t rem = wr - rd;
            if (rem <= BT_FADE_SAMPLES) {
                interp = (interp * (int32_t)rem) / (int32_t)BT_FADE_SAMPLES;
            }
        }

        const int16_t s = (int16_t)(interp > 32767 ? 32767 : interp < -32768 ? -32768 : interp);
        out[2 * f] = s;
        out[2 * f + 1] = s;
        s_phase_q16 += BT_STEP_Q16;
    }

    atomic_store_explicit(&s_rd, rd, memory_order_release);
    return len;
}

static void on_avrc_cmd(bt_avrc_remote_cmd_t cmd, uint8_t volume_pct) {
    if (cmd == BT_AV_CMD_VOL_CHANGED) {
        s_tts_bt_vol_pct(1, volume_pct);
        atomic_store_explicit(&s_vol_q15, pct_to_q15(volume_pct), memory_order_relaxed);
    }
}

esp_err_t bt_audio_init(void) {
    s_ring = heap_caps_calloc(BT_RING_SAMPLES, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_ring) {
        ESP_LOGE(TAG, "Failed to allocate 256 KB BT PSRAM ring buffer");
        return ESP_ERR_NO_MEM;
    }
    atomic_store_explicit(&s_vol_q15, pct_to_q15(80), memory_order_relaxed);
    s_cur_gain = (int32_t)pct_to_q15(80);
    s_tts_bt_vol_pct(1, 80);

    const esp_err_t err = bt_a2dp_source_start(bt_pcm_cb, on_avrc_cmd);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bt_a2dp_source_start failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "Classic BT A2DP Source ready (24 kHz -> 44.1 kHz stereo, 256 KB PSRAM ring)");
    return ESP_OK;
}
