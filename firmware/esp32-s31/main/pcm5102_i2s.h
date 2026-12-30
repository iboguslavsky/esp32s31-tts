/* SPDX-License-Identifier: Apache-2.0
 * PCM5102 I2S TX driver for Kanti Tiny on ESP32-S31 (24 kHz, 16-bit mono -> stereo L+R).
 * Uses a lock-free SPSC ring buffer in Octal PSRAM so kt_sink (called on Core 1 with KT_DUAL)
 * can enqueue samples without blocking or stalling synthesis. */
#ifndef PCM5102_I2S_H
#define PCM5102_I2S_H

#include <stdint.h>
#include "esp_err.h"

#define PCM5102_SAMPLE_RATE_HZ 24000

esp_err_t pcm5102_i2s_init(void);
void pcm5102_i2s_deinit(void);

/* Set software output volume in [0, 100] percent (thread-safe). */
void pcm5102_i2s_set_volume(uint8_t pct);
uint8_t pcm5102_i2s_get_volume(void);

/* Kanti kt_sink callback: safe to call from Core 1. Copies mono int16 PCM into the PSRAM ring. */
void pcm5102_i2s_sink(const int16_t *pcm, int n, void *user);

/* Wait until the ring buffer finishes draining to I2S DMA (bounded by timeout_ms). */
void pcm5102_i2s_drain(uint32_t timeout_ms);

/* Reset counters / query ring underruns since init or last reset. */
uint32_t pcm5102_i2s_underruns(void);
void pcm5102_i2s_reset_stats(void);

#endif /* PCM5102_I2S_H */
