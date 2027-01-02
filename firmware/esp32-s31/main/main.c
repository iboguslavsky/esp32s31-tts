/* SPDX-License-Identifier: Apache-2.0
 * Kanti Tiny on ESP32-S31-Zero (bt-classic branch):
 *  - Thread-safe mutex wrapper around kt_say() (kt.c uses static globals)
 *  - Wired PCM5102A I2S playback OR Classic Bluetooth A2DP Source speaker output
 *  - Interactive USB-C Serial/JTAG CLI (linenoise + 10-entry history)
 *  - 50-sentence checksum & speed benchmark against test/expected.txt
 */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bt_a2dp_source.h"
#include "bt_audio.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_chip_info.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "linenoise/linenoise.h"
#include "nvs_flash.h"
#include "kt.h"
#include "pcm5102_i2s.h"
#include "sdkconfig.h"

esp_err_t kt_dual_start(void);          /* kt_dual_s31.c */
void kt_dual_stop(void);                /* kt_dual_s31.c */
void s31_pie_selftest(void);            /* pie_selftest.c */
extern const char lines[] __asm__("_binary_sentences_txt_start");

static SemaphoreHandle_t s_kanti_mutex = NULL;
static bool s_use_bt = false;       /* false = PCM5102A I2S, true = Classic BT A2DP */
static bool s_chime_enabled = false; /* optional two-tone chime before spoken phrases */

static int kanti_say_safe(const char *text, uint32_t seed, kt_sink out, void *user) {
    if (!s_kanti_mutex) return -1;
    xSemaphoreTake(s_kanti_mutex, portMAX_DELAY);
    const int samples = kt_say(text, seed, out, user);
    xSemaphoreGive(s_kanti_mutex);
    return samples;
}

static void checksum(const int16_t *pcm, int n, void *user) {
    uint32_t *sum = user;
    for (int i = 0; i < n; i++) {
        const uint16_t v = (uint16_t)pcm[i];
        *sum = (*sum ^ (v & 255u)) * 16777619u;
        *sum = (*sum ^ (v >> 8)) * 16777619u;
    }
}

static void print_mem_stats(void) {
    printf("internal RAM: %u bytes free min, %u free now, largest block %u, stack high-water %u\n",
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned)uxTaskGetStackHighWaterMark(NULL));
    printf("PSRAM: %u bytes free min, largest block %u\n",
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
}

static void run_benchmark(void) {
    static char line[512];
    int i = 0;
    int64_t work = 0, made = 0;
    for (const char *p = lines; *p;) {
        const size_t n = strcspn(p, "\r\n");
        uint32_t sum = 2166136261u;
        memcpy(line, p, n < sizeof line ? n : sizeof line - 1);
        line[n < sizeof line ? n : sizeof line - 1] = 0;
        p += n;
        p += strspn(p, "\r\n");

        const int64_t t0 = esp_timer_get_time();
        const int samples = kanti_say_safe(line, 0x5EED1234u, checksum, &sum);
        work += esp_timer_get_time() - t0;
        made += samples;
        printf("%d %d %u\n", ++i, samples, (unsigned)sum);
    }

    esp_chip_info_t chip;
    esp_chip_info(&chip);
#ifdef KT_PIE_P4
    const char *how = "vector unit (PIE)";
#else
    const char *how = "plain C";
#endif
    printf("speed: %.3f s work / s speech (%.1f s for %.1f s), %s, %d MHz, chip v%d.%d\n",
           (double)work / 1e6 / ((double)made / PCM5102_SAMPLE_RATE_HZ), (double)work / 1e6,
           (double)made / PCM5102_SAMPLE_RATE_HZ, how, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
           chip.revision / 100, chip.revision % 100);
    print_mem_stats();
}

/* Soft two-tone notification chime (E5 -> A5, ~410 ms incl. trailing pause), zero heap. */
static void play_chime(bool use_bt) {
    static const double k_pi2 = 6.28318530717958647692;
    const int sr = PCM5102_SAMPLE_RATE_HZ;
    const int n1 = (sr * 130) / 1000;   /* 130 ms E5 */
    const int n2 = (sr * 200) / 1000;   /* 200 ms A5 */
    const int gap = (sr * 80) / 1000;   /* 80 ms pause before speech */
    const int total = n1 + n2 + gap;
    int16_t chunk[KT_HOP];
    int sent = 0;

    while (sent < total) {
        int n = total - sent;
        if (n > KT_HOP) n = KT_HOP;
        for (int i = 0; i < n; i++) {
            const int idx = sent + i;
            double s = 0.0;
            if (idx < n1) {
                const double t = (double)idx / sr;
                const double atk = idx < 120 ? (double)idx / 120.0 : 1.0;
                const double env = atk * exp(-t * 14.0);
                s = env * sin(k_pi2 * 659.25 * t);
            } else if (idx < n1 + n2) {
                const int j = idx - n1;
                const double t = (double)j / sr;
                const double atk = j < 120 ? (double)j / 120.0 : 1.0;
                const double env = atk * exp(-t * 10.0);
                s = env * sin(k_pi2 * 880.00 * t);
            }
            chunk[i] = (int16_t)(12000.0 * s);
        }
        if (use_bt) bt_audio_sink(chunk, n, NULL);
        else pcm5102_i2s_sink(chunk, n, NULL);
        sent += n;
    }
}

static void speak_live(const char *text, bool i2s_ok, bool bt_ok) {
    const bool use_bt = s_use_bt && bt_ok;
    const bool use_i2s = !use_bt && i2s_ok;

    if (!use_bt && !use_i2s) {
        printf("ERROR: no active audio output\n");
        return;
    }

    if (use_bt) {
        if (!bt_audio_is_connected()) {
            printf("WARNING: BT speaker not connected yet (run 'bt scan' / 'bt connect <mac>')\n");
        }
        bt_audio_reset_stats();
        if (s_chime_enabled) play_chime(true);
        const int64_t t0 = esp_timer_get_time();
        const int samples = kanti_say_safe(text, 0x5EED1234u, bt_audio_sink, NULL);
        const int64_t work = esp_timer_get_time() - t0;
        if (samples <= 0) {
            printf("ERROR: synth failed (ret=%d)\n", samples);
            return;
        }
        bt_audio_drain(20000);
        const double audio_s = (double)samples / PCM5102_SAMPLE_RATE_HZ;
        const double work_s = (double)work / 1e6;
        printf("spoke [BT]: %d samples (%.2f s audio, %.2f s synth, RTF %.3f, %u underruns)\n",
               samples, audio_s, work_s, audio_s > 0.0 ? work_s / audio_s : 0.0,
               (unsigned)bt_audio_underruns());
    } else {
        pcm5102_i2s_reset_stats();
        if (s_chime_enabled) play_chime(false);
        const int64_t t0 = esp_timer_get_time();
        const int samples = kanti_say_safe(text, 0x5EED1234u, pcm5102_i2s_sink, NULL);
        const int64_t work = esp_timer_get_time() - t0;
        if (samples <= 0) {
            printf("ERROR: synth failed (ret=%d)\n", samples);
            return;
        }
        pcm5102_i2s_drain(20000);
        const double audio_s = (double)samples / PCM5102_SAMPLE_RATE_HZ;
        const double work_s = (double)work / 1e6;
        printf("spoke [I2S]: %d samples (%.2f s audio, %.2f s synth, RTF %.3f, %u underruns)\n",
               samples, audio_s, work_s, audio_s > 0.0 ? work_s / audio_s : 0.0,
               (unsigned)pcm5102_i2s_underruns());
    }
}

static void play_test_tone(int freq_hz, int duration_ms, bool i2s_ok, bool bt_ok) {
    const bool use_bt = s_use_bt && bt_ok;
    if (!use_bt && !i2s_ok) {
        printf("ERROR: no active audio output\n");
        return;
    }
    if (freq_hz < 50 || freq_hz > 8000) freq_hz = 440;
    if (duration_ms < 50 || duration_ms > 5000) duration_ms = 1500;
    const int total = (PCM5102_SAMPLE_RATE_HZ * duration_ms) / 1000;
    const double step = 2.0 * 3.14159265358979323846 * freq_hz / PCM5102_SAMPLE_RATE_HZ;
    int16_t chunk[KT_HOP];
    double phase = 0.0;
    int sent = 0;

    if (use_bt) bt_audio_reset_stats();
    else pcm5102_i2s_reset_stats();

    while (sent < total) {
        int n = total - sent;
        if (n > KT_HOP) n = KT_HOP;
        for (int i = 0; i < n; i++) {
            chunk[i] = (int16_t)(16000.0 * sin(phase));
            phase += step;
        }
        if (use_bt) bt_audio_sink(chunk, n, NULL);
        else pcm5102_i2s_sink(chunk, n, NULL);
        sent += n;
    }
    if (use_bt) {
        bt_audio_drain(duration_ms + 2000);
        printf("tone [BT]: %d Hz %d ms (%u underruns, vol %u%%)\n",
               freq_hz, duration_ms, (unsigned)bt_audio_underruns(), (unsigned)bt_audio_get_volume());
    } else {
        pcm5102_i2s_drain(duration_ms + 2000);
        printf("tone [I2S]: %d Hz %d ms (%u underruns, vol %u%%)\n",
               freq_hz, duration_ms, (unsigned)pcm5102_i2s_underruns(), (unsigned)pcm5102_i2s_get_volume());
    }
}

static void handle_bt_cmd(const char *arg) {
    if (strcmp(arg, "status") == 0 || arg[0] == '\0') {
        bt_a2dp_status_t st;
        bt_a2dp_get_status(&st);
        printf("BT: init=%d scan=%d conn=%d media=%d peer=\"%s\" (%s) codec=%s bitpool=%u out=%s\n",
               st.initialized, st.scanning, st.connected, st.media_started,
               st.peer_name, st.peer_bda_str, st.codec_desc, st.negotiated_bitpool,
               s_use_bt ? "BT" : "I2S");
    } else if (strcmp(arg, "scan") == 0) {
        printf("Scanning for Classic BT audio sinks (8 s)...\n");
        bt_a2dp_scan_start(8, false);
        vTaskDelay(pdMS_TO_TICKS(8500));
        bt_device_info_t devs[BT_SCAN_MAX_DEVICES];
        size_t n = bt_a2dp_get_scan_results(devs, BT_SCAN_MAX_DEVICES);
        printf("Found %u device(s):\n", (unsigned)n);
        for (size_t i = 0; i < n; i++) {
            printf("  [%u] %s  %-28s  rssi=%d  sink=%d\n",
                   (unsigned)i, devs[i].bda_str, devs[i].name, devs[i].rssi, devs[i].is_audio_sink);
        }
    } else if (strncmp(arg, "connect ", 8) == 0) {
        const char *target = arg + 8;
        uint8_t bda[6];
        char name[64] = {0};
        if (bt_parse_bda(target, bda)) {
            printf("Connecting to %s...\n", target);
            bt_a2dp_connect(bda, "");
        } else {
            int idx = atoi(target);
            bt_device_info_t devs[BT_SCAN_MAX_DEVICES];
            size_t n = bt_a2dp_get_scan_results(devs, BT_SCAN_MAX_DEVICES);
            if (idx >= 0 && (size_t)idx < n) {
                strncpy(name, devs[idx].name, sizeof(name) - 1);
                printf("Connecting to [%d] %s (%s)...\n", idx, name, devs[idx].bda_str);
                bt_a2dp_connect(devs[idx].bda, name);
            } else {
                printf("usage: bt connect <AA:BB:CC:DD:EE:FF | scan_index>\n");
            }
        }
    } else if (strcmp(arg, "disconnect") == 0) {
        bt_a2dp_disconnect();
        printf("Disconnecting...\n");
    } else if (strcmp(arg, "forget") == 0) {
        bt_a2dp_forget_all();
        printf("Cleared bonded BT target.\n");
    } else {
        printf("usage: bt <status | scan | connect <mac|idx> | disconnect | forget>\n");
    }
}

static void print_help(void) {
    printf("\nESP32-S31 TTS (bt-classic) Commands\n"
           "  <any text>           Speak via active output (%s)\n"
           "  out <i2s | bt>       Switch output between PCM5102A I2S and Classic BT\n"
           "  bt status|scan|...   scan | connect <mac|idx> | disconnect | forget\n"
           "  chime [on | off]     Toggle pre-speech notification chime (%s)\n"
           "  tone [hz] [ms]       Play a sine test tone\n"
           "  vol [0-100]          Get or set volume\n"
           "  bench                Run 50-sentence checksum & speed benchmark\n"
           "  mem                  Print internal RAM & PSRAM stats\n"
           "  help                 Show this help\n\n",
           s_use_bt ? "BT" : "I2S", s_chime_enabled ? "on" : "off");
}

#define HISTORY_MAX 10
#define LINE_BUF_MAX 512

static void console_init_usb_jtag(void) {
    fflush(stdout);
    fsync(fileno(stdout));
    setvbuf(stdin, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);

    usb_serial_jtag_vfs_set_rx_line_endings(ESP_LINE_ENDINGS_CR);
    usb_serial_jtag_vfs_set_tx_line_endings(ESP_LINE_ENDINGS_CRLF);

    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 512;
    cfg.tx_buffer_size = 512;
    if (usb_serial_jtag_driver_install(&cfg) == ESP_OK) {
        usb_serial_jtag_vfs_use_driver();
    }

    linenoiseSetMultiLine(0);
    linenoiseHistorySetMaxLen(HISTORY_MAX);
    linenoiseSetMaxLineLen(LINE_BUF_MAX - 1);
    linenoiseAllowEmpty(true);
    linenoiseSetDumbMode(0);
}

static void kanti_main_task(void *user) {
    (void)user;

    vTaskDelay(pdMS_TO_TICKS(2000));
    console_init_usb_jtag();

    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_err = nvs_flash_init();
    }
    if (nvs_err != ESP_OK) {
        printf("WARNING: nvs_flash_init failed: %s\n", esp_err_to_name(nvs_err));
    }

    s_kanti_mutex = xSemaphoreCreateMutex();
    if (!s_kanti_mutex) {
        printf("ERROR: failed to create kanti mutex\n");
        vTaskDelete(NULL);
        return;
    }

    if (kt_dual_start() != ESP_OK) {
        printf("ERROR: kt_dual_start failed\n");
        vTaskDelete(NULL);
        return;
    }

    const int64_t ti0 = esp_timer_get_time();
    kt_init();
    printf("kt_init: %.1f ms\n", (double)(esp_timer_get_time() - ti0) / 1e3);
    s31_pie_selftest();

    bool i2s_ok = false;
#ifdef CONFIG_KANTI_I2S_ENABLE
    i2s_ok = (pcm5102_i2s_init() == ESP_OK);
#endif
    bool bt_ok = (bt_audio_init() == ESP_OK);
    printf("outputs: I2S=%s  BT_A2DP=%s\n", i2s_ok ? "OK" : "ERR", bt_ok ? "OK" : "ERR");
    print_mem_stats();

    print_help();
    for (;;) {
        char *line = linenoise("tts> ");
        if (!line) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        char *s = line;
        while (*s && isspace((unsigned char)*s)) s++;
        size_t slen = strlen(s);
        while (slen > 0 && isspace((unsigned char)s[slen - 1])) s[--slen] = '\0';

        if (slen > 0) {
            linenoiseHistoryAdd(s);
            if (strcmp(s, "help") == 0) {
                print_help();
            } else if (strcmp(s, "mem") == 0) {
                print_mem_stats();
            } else if (strcmp(s, "bench") == 0) {
                run_benchmark();
            } else if (strcmp(s, "out bt") == 0) {
                if (bt_ok) { s_use_bt = true; printf("output: Classic BT A2DP\n"); }
                else printf("ERROR: BT not initialized\n");
            } else if (strcmp(s, "out i2s") == 0) {
                if (i2s_ok) { s_use_bt = false; printf("output: PCM5102A I2S\n"); }
                else printf("ERROR: I2S not initialized\n");
            } else if (strcmp(s, "bt") == 0) {
                handle_bt_cmd("status");
            } else if (strncmp(s, "bt ", 3) == 0) {
                handle_bt_cmd(s + 3);
            } else if (strcmp(s, "chime") == 0) {
                printf("chime: %s\n", s_chime_enabled ? "on" : "off");
            } else if (strcmp(s, "chime on") == 0) {
                s_chime_enabled = true;
                printf("chime: on\n");
            } else if (strcmp(s, "chime off") == 0) {
                s_chime_enabled = false;
                printf("chime: off\n");
            } else if (strcmp(s, "tone") == 0 || strncmp(s, "tone ", 5) == 0) {
                int hz = 440, ms = 1500;
                if (s[4] == ' ') sscanf(s + 5, "%d %d", &hz, &ms);
                play_test_tone(hz, ms, i2s_ok, bt_ok);
            } else if (strcmp(s, "vol") == 0) {
                printf("volume: %u%% (%s)\n",
                       (unsigned)(s_use_bt ? bt_audio_get_volume() : pcm5102_i2s_get_volume()),
                       s_use_bt ? "BT" : "I2S");
            } else if (strncmp(s, "vol ", 4) == 0) {
                const int v = atoi(s + 4);
                if (v < 0 || v > 100) printf("usage: vol <0-100>\n");
                else {
                    pcm5102_i2s_set_volume((uint8_t)v);
                    bt_audio_set_volume((uint8_t)v);
                    printf("volume set to %d%%\n", v);
                }
            } else {
                speak_live(s, i2s_ok, bt_ok);
            }
        }
        linenoiseFree(line);
    }
}

void app_main(void) {
    xTaskCreatePinnedToCore(kanti_main_task, "kanti", 12288, NULL, 5, NULL, 0);
}
