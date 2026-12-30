/* SPDX-License-Identifier: Apache-2.0
 * Classic Bluetooth A2DP Source audio bridge for Kanti Tiny on ESP32-S31.
 * Resamples 24 kHz mono PCM from a lock-free Octal PSRAM ring buffer to
 * 44.1 kHz stereo SBC using a Q16.16 linear interpolator. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t bt_audio_init(void);
void bt_audio_sink(const int16_t *pcm, int n, void *user);
void bt_audio_drain(uint32_t timeout_ms);
void bt_audio_set_volume(uint8_t pct);
uint8_t bt_audio_get_volume(void);
uint32_t bt_audio_underruns(void);
void bt_audio_reset_stats(void);
bool bt_audio_is_connected(void);
