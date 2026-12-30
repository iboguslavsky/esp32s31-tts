/* SPDX-License-Identifier: Apache-2.0
 * Kanti Tiny on ESP32-S31-Zero:
 *  - Thread-safe mutex wrapper around kt_say() (kt.c uses static globals)
 *  - PCM5102 I2S playback via lock-free PSRAM ring buffer
 *  - Interactive USB-C Serial/JTAG line reader (speak any typed sentence live)
 *  - 50-sentence checksum & speed benchmark against test/expected.txt
 */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
#include "kt.h"
#include "pcm5102_i2s.h"
#include "sdkconfig.h"

esp_err_t kt_dual_start(void);          /* kt_dual_s31.c */
void kt_dual_stop(void);                /* kt_dual_s31.c */
void s31_pie_selftest(void);            /* pie_selftest.c */
extern const char lines[] __asm__("_binary_sentences_txt_start");

static SemaphoreHandle_t s_kanti_mutex = NULL;

/* Thread-safe wrapper: kt.c is single-instance (non-reentrant static globals). */
static int kanti_say_safe(const char *text, uint32_t seed, kt_sink out, void *user) {
    if (!s_kanti_mutex) {
        return -1;
    }
    xSemaphoreTake(s_kanti_mutex, portMAX_DELAY);
    const int samples = kt_say(text, seed, out, user);
    xSemaphoreGive(s_kanti_mutex);
    return samples;
}

#ifdef CONFIG_KANTI_ENABLE_TICK_YIELD
/* Optional hook if you enable CONFIG_ESP_TASK_WDT_EN and compile kt.c with -DKT_TICK. */
void kt_tick(void) {
    static int64_t last_us = 0;
    const int64_t now = esp_timer_get_time();
    if (now - last_us > 500000) {
        last_us = now;
        vTaskDelay(1);
    }
}
#endif

static void checksum(const int16_t *pcm, int n, void *user) {
    uint32_t *sum = user;
    for (int i = 0; i < n; i++) {
        const uint16_t v = (uint16_t)pcm[i];
        *sum = (*sum ^ (v & 255u)) * 16777619u;
        *sum = (*sum ^ (v >> 8)) * 16777619u;
    }
}

static void print_mem_stats(void) {
    printf("internal RAM: %u bytes free min, largest block %u, stack high-water %u\n",
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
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
    printf("speed: %.3f seconds of work for each second of speech (%.1f s for %.1f s), %s, %d MHz, chip v%d.%d\n",
           (double)work / 1e6 / ((double)made / PCM5102_SAMPLE_RATE_HZ), (double)work / 1e6,
           (double)made / PCM5102_SAMPLE_RATE_HZ, how, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
           chip.revision / 100, chip.revision % 100);
    print_mem_stats();
}

static void speak_live(const char *text, bool i2s_ok) {
    if (!i2s_ok) {
        uint32_t sum = 2166136261u;
        const int64_t t0 = esp_timer_get_time();
        const int samples = kanti_say_safe(text, 0x5EED1234u, checksum, &sum);
        const int64_t work = esp_timer_get_time() - t0;
        printf("synth (no I2S): %d samples (%.2f s audio, %.2f s work, RTF %.3f, sum %u)\n",
               samples, (double)samples / PCM5102_SAMPLE_RATE_HZ, (double)work / 1e6,
               samples > 0 ? (double)work / 1e6 / ((double)samples / PCM5102_SAMPLE_RATE_HZ) : 0.0,
               (unsigned)sum);
        return;
    }

    pcm5102_i2s_reset_stats();
    const int64_t t0 = esp_timer_get_time();
    const int samples = kanti_say_safe(text, 0x5EED1234u, pcm5102_i2s_sink, NULL);
    const int64_t work = esp_timer_get_time() - t0;
    if (samples <= 0) {
        printf("ERROR: could not synthesize text (ret=%d)\n", samples);
        return;
    }
    pcm5102_i2s_drain(20000);
    const double audio_s = (double)samples / PCM5102_SAMPLE_RATE_HZ;
    const double work_s = (double)work / 1e6;
    printf("spoke: %d samples (%.2f s audio, %.2f s synth, RTF %.3f, %u I2S underruns)\n",
           samples, audio_s, work_s, audio_s > 0.0 ? work_s / audio_s : 0.0,
           (unsigned)pcm5102_i2s_underruns());
}

static void play_test_tone(int freq_hz, int duration_ms, bool i2s_ok) {
    if (!i2s_ok) {
        printf("ERROR: I2S not initialized\n");
        return;
    }
    if (freq_hz < 50 || freq_hz > 8000) freq_hz = 440;
    if (duration_ms < 50 || duration_ms > 5000) duration_ms = 1500;
    const int total = (PCM5102_SAMPLE_RATE_HZ * duration_ms) / 1000;
    const double step = 2.0 * 3.14159265358979323846 * freq_hz / PCM5102_SAMPLE_RATE_HZ;
    int16_t chunk[KT_HOP];
    pcm5102_i2s_reset_stats();
    double phase = 0.0;
    int sent = 0;
    while (sent < total) {
        int n = total - sent;
        if (n > KT_HOP) n = KT_HOP;
        for (int i = 0; i < n; i++) {
            chunk[i] = (int16_t)(16000.0 * sin(phase));
            phase += step;
        }
        pcm5102_i2s_sink(chunk, n, NULL);
        sent += n;
    }
    pcm5102_i2s_drain(duration_ms + 2000);
    printf("tone: %d Hz for %d ms (%d samples, %u I2S underruns, vol %u%%)\n",
           freq_hz, duration_ms, sent, (unsigned)pcm5102_i2s_underruns(),
           (unsigned)pcm5102_i2s_get_volume());
}

static void print_help(void) {
    printf("\nKanti TTS USB-C Serial Input\n"
           "  <any text>     Speak the line via PCM5102 I2S\n"
           "  tone [hz] [ms] Play a sine test tone (default 440 Hz, 1500 ms)\n"
           "  vol [0-100]    Get or set output volume\n"
           "  bench          Run 50-sentence checksum & speed benchmark\n"
           "  mem            Print internal RAM & PSRAM stats\n"
           "  help           Show this help\n\n");
}

#define HISTORY_MAX 10
#define LINE_BUF_MAX 512

/* Install the interrupt-driven USB Serial/JTAG driver + linenoise (same stack as esp_console). */
static void console_init_usb_jtag(void) {
    /* Drain any bytes waiting in the TX FIFO, disable stdio buffering */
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

    vTaskDelay(pdMS_TO_TICKS(2000));    /* time for USB-C monitor to connect */
    console_init_usb_jtag();

    s_kanti_mutex = xSemaphoreCreateMutex();
    if (!s_kanti_mutex) {
        printf("ERROR: failed to create kanti mutex\n");
        vTaskDelete(NULL);
        return;
    }

    const esp_err_t err = kt_dual_start();
    if (err != ESP_OK) {
        printf("ERROR: kt_dual_start failed: %s\n", esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }

    const int64_t ti0 = esp_timer_get_time();
    kt_init();
    const int64_t init_us = esp_timer_get_time() - ti0;
    printf("kt_init: %.1f ms\n", (double)init_us / 1e3);
    s31_pie_selftest();

    bool i2s_ok = false;
#ifdef CONFIG_KANTI_I2S_ENABLE
    if (pcm5102_i2s_init() == ESP_OK) {
        i2s_ok = true;
    } else {
        printf("WARNING: PCM5102 I2S init failed; continuing without audio output\n");
    }
#ifdef CONFIG_KANTI_I2S_PLAY_GREETING
    if (i2s_ok) {
        speak_live("Hello, I am Kanti running on the E S P thirty-two S thirty-one.", true);
    }
#endif
#endif

#ifdef CONFIG_KANTI_RUN_BENCHMARK
    run_benchmark();
#else
    print_mem_stats();
#endif

    print_help();
    for (;;) {
        char *line = linenoise("tts> ");
        if (!line) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        /* Trim leading/trailing whitespace */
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
            } else if (strcmp(s, "tone") == 0 || strncmp(s, "tone ", 5) == 0) {
                int hz = 440, ms = 1500;
                if (s[4] == ' ') {
                    sscanf(s + 5, "%d %d", &hz, &ms);
                }
                play_test_tone(hz, ms, i2s_ok);
            } else if (strcmp(s, "vol") == 0) {
                printf("volume: %u%%\n", (unsigned)pcm5102_i2s_get_volume());
            } else if (strncmp(s, "vol ", 4) == 0) {
                const int v = atoi(s + 4);
                if (v < 0 || v > 100) {
                    printf("usage: vol <0-100>\n");
                } else {
                    pcm5102_i2s_set_volume((uint8_t)v);
                    printf("volume set to %d%%\n", v);
                }
            } else {
                speak_live(s, i2s_ok);
            }
        }
        linenoiseFree(line);
    }
}

void app_main(void) {
    /* Priority 5 on Core 0 matches kt_say()'s expected calling core under KT_DUAL. */
    xTaskCreatePinnedToCore(kanti_main_task, "kanti", 12288, NULL, 5, NULL, 0);
}
