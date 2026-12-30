/* SPDX-License-Identifier: Apache-2.0
 * PCM5102 I2S TX driver for Kanti Tiny on ESP32-S31.
 *
 * Wiring (PCM5102 module -> Waveshare ESP32-S31-Zero):
 *   VIN  -> 3V3 (or 5V if board has onboard 3.3V LDO)
 *   GND  -> GND
 *   SCK  -> GND  (REQUIRED: selects internal PLL; floating = silent!)
 *   BCK  -> CONFIG_KANTI_I2S_BCLK_GPIO
 *   LCK  -> CONFIG_KANTI_I2S_WS_GPIO
 *   DIN  -> CONFIG_KANTI_I2S_DOUT_GPIO
 *   XMT  -> 3V3  (unmute; tie high if not already pulled up on PCB)
 */
#include "pcm5102_i2s.h"

#include <stdatomic.h>
#include <string.h>
#include "driver/i2s_std.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#ifdef CONFIG_KANTI_I2S_ENABLE

#define IS_RESERVED_S31_ZERO_PIN(p) ((p) == 33 || (p) == 34 || (p) == 60 || (p) == 61)
#if IS_RESERVED_S31_ZERO_PIN(CONFIG_KANTI_I2S_BCLK_GPIO) || \
    IS_RESERVED_S31_ZERO_PIN(CONFIG_KANTI_I2S_WS_GPIO)   || \
    IS_RESERVED_S31_ZERO_PIN(CONFIG_KANTI_I2S_DOUT_GPIO)
#warning "Selected I2S GPIO collides with a reserved ESP32-S31-Zero pin (GPIO33/34 USB, GPIO60 LED, GPIO61 BOOT)."
#endif

static const char *TAG = "pcm5102_i2s";

/* Feeder chunk: 256 mono frames -> 256 stereo frames (1024 bytes, ~10.7 ms @ 24 kHz) */
#define FEED_FRAMES 256

static i2s_chan_handle_t s_tx = NULL;
static TaskHandle_t s_task = NULL;
static int16_t *s_ring = NULL;      /* mono int16 samples in Octal PSRAM (power-of-two capacity) */
static size_t s_cap = 0;            /* capacity in samples */
static size_t s_mask = 0;

static atomic_size_t s_rd = 0;      /* consumer index (feeder task) */
static atomic_size_t s_wr = 0;      /* producer index (kt_sink on Core 1) */
static atomic_uint s_vol_q15 = 0;   /* smoothed target gain in Q15 [0..32768] */
static atomic_uint s_underruns = 0;
static atomic_bool s_run = false;
static atomic_bool s_playing = false;  /* true once prebuffer threshold met until drained */
static atomic_bool s_flushing = false; /* set by drain() so short utterances play immediately */
static size_t s_prebuf_samples = 0;

static size_t round_down_pow2(size_t v) {
    size_t p = 1;
    while ((p << 1) <= v && (p << 1) > p) {
        p <<= 1;
    }
    return p;
}

static uint32_t pct_to_q15(uint8_t pct) {
    if (pct > 100) pct = 100;
    return ((uint32_t)pct * 32768u + 50u) / 100u;
}

void pcm5102_i2s_set_volume(uint8_t pct) {
    atomic_store_explicit(&s_vol_q15, pct_to_q15(pct), memory_order_relaxed);
}

uint8_t pcm5102_i2s_get_volume(void) {
    const uint32_t q = atomic_load_explicit(&s_vol_q15, memory_order_relaxed);
    return (uint8_t)((q * 100u + 16384u) >> 15);
}

uint32_t pcm5102_i2s_underruns(void) {
    return atomic_load_explicit(&s_underruns, memory_order_relaxed);
}

void pcm5102_i2s_reset_stats(void) {
    atomic_store_explicit(&s_underruns, 0, memory_order_relaxed);
}

/* Lock-free SPSC push from kt_sink (runs on Core 1 with KT_DUAL). */
void pcm5102_i2s_sink(const int16_t *pcm, int n, void *user) {
    (void)user;
    if (!s_ring || !pcm || n <= 0) {
        return;
    }
    size_t wr = atomic_load_explicit(&s_wr, memory_order_relaxed);
    size_t i = 0;
    const size_t total = (size_t)n;

    while (i < total) {
        const size_t rd = atomic_load_explicit(&s_rd, memory_order_acquire);
        const size_t free_slots = (s_cap - 1) - (wr - rd);
        if (free_slots == 0) {
            /* Back-pressure briefly if producer outruns real-time 24 kHz playback */
            vTaskDelay(1);
            continue;
        }
        size_t chunk = total - i;
        if (chunk > free_slots) chunk = free_slots;

        const size_t pos = wr & s_mask;
        size_t first = s_cap - pos;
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

void pcm5102_i2s_drain(uint32_t timeout_ms) {
    atomic_store_explicit(&s_flushing, true, memory_order_release);
    const TickType_t start = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(timeout_ms);
    for (;;) {
        const size_t wr = atomic_load_explicit(&s_wr, memory_order_acquire);
        const size_t rd = atomic_load_explicit(&s_rd, memory_order_acquire);
        if (wr == rd) {
            /* Give all 6 DMA descriptors (~64 ms) time to clock out clean silence */
            vTaskDelay(pdMS_TO_TICKS(80));
            atomic_store_explicit(&s_playing, false, memory_order_release);
            atomic_store_explicit(&s_flushing, false, memory_order_release);
            return;
        }
        if ((xTaskGetTickCount() - start) >= limit) {
            ESP_LOGW(TAG, "Drain timeout (%u ms), %u samples remaining",
                     (unsigned)timeout_ms, (unsigned)(wr - rd));
            atomic_store_explicit(&s_playing, false, memory_order_release);
            atomic_store_explicit(&s_flushing, false, memory_order_release);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

static void i2s_feeder_task(void *arg) {
    (void)arg;
    static int16_t stereo[FEED_FRAMES * 2]; /* L, R interleaved */
    int32_t cur_gain = (int32_t)atomic_load_explicit(&s_vol_q15, memory_order_relaxed);

    while (atomic_load_explicit(&s_run, memory_order_acquire)) {
        const size_t wr = atomic_load_explicit(&s_wr, memory_order_acquire);
        size_t rd = atomic_load_explicit(&s_rd, memory_order_relaxed);
        const size_t avail = wr - rd;
        const int32_t target_gain = (int32_t)atomic_load_explicit(&s_vol_q15, memory_order_relaxed);

        bool playing = atomic_load_explicit(&s_playing, memory_order_acquire);
        const bool flushing = atomic_load_explicit(&s_flushing, memory_order_acquire);
        if (!playing && avail > 0 && (avail >= s_prebuf_samples || flushing)) {
            playing = true;
            atomic_store_explicit(&s_playing, true, memory_order_release);
        }

        if (!playing || avail == 0) {
            if (playing && avail == 0 && !flushing) {
                atomic_fetch_add_explicit(&s_underruns, 1, memory_order_relaxed);
            }
            memset(stereo, 0, sizeof(stereo));
        } else {
            size_t take = avail < FEED_FRAMES ? avail : FEED_FRAMES;
            const size_t fade_samples = 240; /* 10 ms @ 24 kHz linear tail fade-out */
            for (size_t i = 0; i < take; i++) {
                /* Simple ramp prevents zipper clicks on live volume changes */
                if (cur_gain < target_gain) cur_gain += (target_gain - cur_gain + 63) >> 6;
                else if (cur_gain > target_gain) cur_gain -= (cur_gain - target_gain + 63) >> 6;

                int32_t s = ((int32_t)s_ring[(rd + i) & s_mask] * cur_gain) >> 15;
                if (flushing) {
                    const size_t rem = avail - i;
                    if (rem <= fade_samples) {
                        s = (s * (int32_t)rem) / (int32_t)fade_samples;
                    }
                }
                const int16_t out = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
                stereo[2 * i] = out;     /* Left */
                stereo[2 * i + 1] = out; /* Right */
            }
            if (take < FEED_FRAMES) {
                memset(stereo + take * 2, 0, (FEED_FRAMES - take) * 2 * sizeof(int16_t));
            }
            rd += take;
            atomic_store_explicit(&s_rd, rd, memory_order_release);
        }

        size_t written = 0;
        const esp_err_t err = i2s_channel_write(s_tx, stereo, sizeof(stereo), &written, pdMS_TO_TICKS(100));
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "i2s_channel_write failed: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    vTaskDelete(NULL);
}

esp_err_t pcm5102_i2s_init(void) {
    if (s_tx != NULL) {
        return ESP_OK;
    }

    const size_t want_bytes = (size_t)CONFIG_KANTI_I2S_RING_KB * 1024u;
    const size_t cap = round_down_pow2(want_bytes / sizeof(int16_t));
    s_ring = heap_caps_calloc(cap, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_ring) {
        ESP_LOGW(TAG, "PSRAM ring alloc (%u B) failed, falling back to internal RAM (16 KB)",
                 (unsigned)(cap * sizeof(int16_t)));
        const size_t fallback_cap = 8192;
        s_ring = heap_caps_calloc(fallback_cap, sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!s_ring) {
            return ESP_ERR_NO_MEM;
        }
        s_cap = fallback_cap;
    } else {
        s_cap = cap;
    }
    s_mask = s_cap - 1;

    atomic_store_explicit(&s_rd, 0, memory_order_relaxed);
    atomic_store_explicit(&s_wr, 0, memory_order_relaxed);
    atomic_store_explicit(&s_underruns, 0, memory_order_relaxed);
    atomic_store_explicit(&s_playing, false, memory_order_relaxed);
    atomic_store_explicit(&s_flushing, false, memory_order_relaxed);
    s_prebuf_samples = ((size_t)CONFIG_KANTI_I2S_PREBUFFER_MS * PCM5102_SAMPLE_RATE_HZ) / 1000u;
    if (s_prebuf_samples >= s_cap / 2) {
        s_prebuf_samples = s_cap / 2;
    }
    pcm5102_i2s_set_volume(CONFIG_KANTI_I2S_VOLUME_PCT);

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = FEED_FRAMES;
    chan_cfg.auto_clear = true;

    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel failed: %s", esp_err_to_name(err));
        pcm5102_i2s_deinit();
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(PCM5102_SAMPLE_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED, /* PCM5102 SCK tied to GND -> internal PLL */
            .bclk = CONFIG_KANTI_I2S_BCLK_GPIO,
            .ws = CONFIG_KANTI_I2S_WS_GPIO,
            .dout = CONFIG_KANTI_I2S_DOUT_GPIO,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    err = i2s_channel_init_std_mode(s_tx, &std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_init_std_mode failed: %s", esp_err_to_name(err));
        pcm5102_i2s_deinit();
        return err;
    }

    err = i2s_channel_enable(s_tx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_enable failed: %s", esp_err_to_name(err));
        pcm5102_i2s_deinit();
        return err;
    }

    atomic_store_explicit(&s_run, true, memory_order_release);
    /* Core 0 prio 8: keeps DMA fed smoothly without preempting Core 1 kt_sound (prio 10). */
    const BaseType_t ok = xTaskCreatePinnedToCore(i2s_feeder_task, "i2s_feed", 4096, NULL, 8, &s_task, 0);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create i2s_feed task");
        pcm5102_i2s_deinit();
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "PCM5102 I2S ready: %d Hz 16-bit stereo (L+R), BCK=%d WS=%d DOUT=%d, ring=%u samples (%.2f s), vol=%u%%",
             PCM5102_SAMPLE_RATE_HZ,
             CONFIG_KANTI_I2S_BCLK_GPIO, CONFIG_KANTI_I2S_WS_GPIO, CONFIG_KANTI_I2S_DOUT_GPIO,
             (unsigned)s_cap, (double)s_cap / PCM5102_SAMPLE_RATE_HZ, (unsigned)pcm5102_i2s_get_volume());
    return ESP_OK;
}

void pcm5102_i2s_deinit(void) {
    if (s_task) {
        atomic_store_explicit(&s_run, false, memory_order_release);
        vTaskDelay(pdMS_TO_TICKS(150));
        s_task = NULL;
    }
    if (s_tx) {
        i2s_channel_disable(s_tx);
        i2s_del_channel(s_tx);
        s_tx = NULL;
    }
    if (s_ring) {
        heap_caps_free(s_ring);
        s_ring = NULL;
        s_cap = 0;
        s_mask = 0;
    }
}

#else /* !CONFIG_KANTI_I2S_ENABLE */

esp_err_t pcm5102_i2s_init(void) { return ESP_OK; }
void pcm5102_i2s_deinit(void) {}
void pcm5102_i2s_set_volume(uint8_t pct) { (void)pct; }
uint8_t pcm5102_i2s_get_volume(void) { return 0; }
void pcm5102_i2s_sink(const int16_t *pcm, int n, void *user) { (void)pcm; (void)n; (void)user; }
void pcm5102_i2s_drain(uint32_t timeout_ms) { (void)timeout_ms; }
uint32_t pcm5102_i2s_underruns(void) { return 0; }
void pcm5102_i2s_reset_stats(void) {}

#endif /* CONFIG_KANTI_I2S_ENABLE */
