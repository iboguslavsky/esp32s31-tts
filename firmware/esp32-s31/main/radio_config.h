/* SPDX-License-Identifier: Apache-2.0
 * Minimal NVS persistence shim replacing ble_radio's radio_config.h
 * for bt_a2dp_source.c (stores last paired Classic BT speaker BDA/name). */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "nvs.h"

#define BT_NVS_NS         "tts_bt"
#define RADIO_BT_PIN_MAX  17
#define RADIO_BT_NAME_MAX 64

static inline uint8_t s_tts_bt_vol_pct(int set, uint8_t val) {
    static uint8_t vol = 80;
    if (set) vol = val > 100 ? 100 : val;
    return vol;
}

static inline void radio_config_set_bt_target(const uint8_t bda[6], const char *name) {
    nvs_handle_t h;
    if (nvs_open(BT_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "bda", bda, 6);
    if (name && name[0]) nvs_set_str(h, "name", name);
    nvs_commit(h);
    nvs_close(h);
}

static inline bool radio_config_get_bt_target(uint8_t out_bda[6], char *out_name, size_t name_sz, bool *out_auto) {
    nvs_handle_t h;
    if (nvs_open(BT_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = 6;
    esp_err_t err = nvs_get_blob(h, "bda", out_bda, &len);
    if (err != ESP_OK || len != 6) {
        nvs_close(h);
        return false;
    }
    if (out_name && name_sz > 0) {
        size_t nlen = name_sz;
        if (nvs_get_str(h, "name", out_name, &nlen) != ESP_OK) {
            out_name[0] = '\0';
        }
    }
    if (out_auto) *out_auto = true;
    nvs_close(h);
    return true;
}

static inline void radio_config_clear_bt_target(void) {
    nvs_handle_t h;
    if (nvs_open(BT_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_key(h, "bda");
    nvs_erase_key(h, "name");
    nvs_commit(h);
    nvs_close(h);
}

static inline void radio_config_get_bt_pin(char *out_pin, size_t sz) {
    if (out_pin && sz > 0) {
        strncpy(out_pin, "0000", sz - 1);
        out_pin[sz - 1] = '\0';
    }
}

static inline void radio_config_get_volume(uint8_t *out_vol, bool *out_muted) {
    if (out_vol) *out_vol = s_tts_bt_vol_pct(0, 0);
    if (out_muted) *out_muted = false;
}
