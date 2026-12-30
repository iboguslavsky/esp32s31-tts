/* SPDX-License-Identifier: Apache-2.0
 * Minimal on-device self-test for ESP32-S31 PIE (xespv2p2) vs plain C
 * using the exact kt_p4.inc loops, testing both Internal RAM and PSRAM. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "sdkconfig.h"

#ifdef KT_PIE_P4
#include "kt_p4.inc"

static void c_planes(const uint8_t *b, int8_t *o, int n) {
    for (; n--; b += 48)
        for (int g = 0; g < 8; g++)
            for (int a = 0; a < 16; a++)
                *o++ = (int8_t)(((b[(g >> 2) * 16 + a] >> (2 * (g & 3)) & 3) | (b[32 + a] >> g & 1) << 2) - 4);
}
static void c_nibbles(const uint8_t *b, int8_t *o, int n) {
    for (; n--; b += 16)
        for (int g = 0; g < 8; g += 4)
            for (int a = 0; a < 16; a++)
                *o++ = (int8_t)((b[a] >> g & 15) - 8);
}
static int32_t c_dot8(const int8_t *w, const int8_t *x, int c) {
    int32_t a = 0;
    for (int i = 0; i < 16 * c; i++) a += (int32_t)w[i] * x[i];
    return a;
}

static void check_buf(const char *label, const uint8_t *src_p, const uint8_t *src_n,
                      const int8_t *w, const int8_t *x) {
    static int8_t o_pie[256] __attribute__((aligned(16)));
    static int8_t o_ref[256] __attribute__((aligned(16)));

    memset(o_pie, 0x55, sizeof(o_pie));
    memset(o_ref, 0xAA, sizeof(o_ref));
    planes(src_p, o_pie, 2);
    c_planes(src_p, o_ref, 2);
    int p_diff = 0;
    for (int i = 0; i < 256; i++) if (o_pie[i] != o_ref[i]) { p_diff++; if (p_diff <= 20) printf("  planes[%s][%d]: pie=%d ref=%d\n", label, i, o_pie[i], o_ref[i]); }

    memset(o_pie, 0x55, sizeof(o_pie));
    memset(o_ref, 0xAA, sizeof(o_ref));
    nibbles(src_n, o_pie, 4);
    c_nibbles(src_n, o_ref, 4);
    int n_diff = 0;
    for (int i = 0; i < 128; i++) if (o_pie[i] != o_ref[i]) { n_diff++; if (n_diff <= 4) printf("  nibbles[%s][%d]: pie=%d ref=%d\n", label, i, o_pie[i], o_ref[i]); }

    int d_fail = 0;
    for (int c = 1; c <= 8; c++) {
        const int32_t dp = dot8(w, x, c);
        const int32_t dr = c_dot8(w, x, c);
        if (dp != dr) {
            d_fail++;
            printf("  dot8[%s][c=%d]: pie=%ld ref=%ld\n", label, c, (long)dp, (long)dr);
        }
    }

    printf("PIE selftest [%s]: planes=%s(%d) nibbles=%s(%d) dot8=%s(%d)\n",
           label, p_diff ? "FAIL" : "OK", p_diff,
           n_diff ? "FAIL" : "OK", n_diff,
           d_fail ? "FAIL" : "OK", d_fail);
}

void s31_pie_selftest(void) {
    static uint8_t s_p[96] __attribute__((aligned(16)));
    static uint8_t s_n[64] __attribute__((aligned(16)));
    static int8_t s_w[128] __attribute__((aligned(16)));
    static int8_t s_x[128] __attribute__((aligned(16)));

    uint32_t r = 0x12345678u;
    for (int i = 0; i < 96; i++) { r = r * 1664525u + 1013904223u; s_p[i] = (uint8_t)(r >> 24); }
    for (int i = 0; i < 64; i++) { r = r * 1664525u + 1013904223u; s_n[i] = (uint8_t)(r >> 24); }
    for (int i = 0; i < 128; i++) { r = r * 1664525u + 1013904223u; s_w[i] = (int8_t)((r >> 24) & 0x7F) - 64; }
    for (int i = 0; i < 128; i++) { r = r * 1664525u + 1013904223u; s_x[i] = (int8_t)((r >> 24) & 0x7F) - 64; }

    check_buf("IRAM", s_p, s_n, s_w, s_x);

    uint8_t *ps_p = heap_caps_aligned_alloc(16, 96, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *ps_n = heap_caps_aligned_alloc(16, 64, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int8_t *ps_w = heap_caps_aligned_alloc(16, 128, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int8_t *ps_x = heap_caps_aligned_alloc(16, 128, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ps_p && ps_n && ps_w && ps_x) {
        memcpy(ps_p, s_p, 96);
        memcpy(ps_n, s_n, 64);
        memcpy(ps_w, s_w, 128);
        memcpy(ps_x, s_x, 128);
        check_buf("PSRAM", ps_p, ps_n, ps_w, ps_x);
    } else {
        printf("PIE selftest [PSRAM]: alloc failed\n");
    }
    heap_caps_free(ps_p);
    heap_caps_free(ps_n);
    heap_caps_free(ps_w);
    heap_caps_free(ps_x);
}
#else
void s31_pie_selftest(void) {
    printf("PIE selftest: skipped (plain C build)\n");
}
#endif
