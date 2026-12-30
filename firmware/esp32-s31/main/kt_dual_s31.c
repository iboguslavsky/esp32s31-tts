/* SPDX-License-Identifier: Apache-2.0
 * Optimized two-core hooks for ESP32-S31 (FreeRTOS, RISC-V RVWMO):
 *  - Uses direct-to-task notifications instead of binary semaphores (lower cross-core latency, zero semaphore heap).
 *  - Uses C11 atomic acquire/release for proper RVWMO cross-core ordering of job/arg.
 *  - Checks allocation/task creation results, guards against double-init, and provides kt_dual_stop().
 */
#include <stdatomic.h>
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "kt.h"

static const char *TAG = "kt_dual_s31";

static TaskHandle_t s_worker = NULL;
static TaskHandle_t s_caller = NULL;
static void (*s_job)(void *) = NULL;
static void *s_arg = NULL;
static atomic_int s_state = 0; /* 0 = idle, 1 = job ready, 2 = stop */

static void worker_task(void *u) {
    (void)u;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const int st = atomic_load_explicit(&s_state, memory_order_acquire);
        if (st == 2) {
            break;
        }
        if (st == 1) {
            void (*fn)(void *) = s_job;
            void *a = s_arg;
            fn(a);
            atomic_store_explicit(&s_state, 0, memory_order_release);
            if (s_caller) {
                xTaskNotifyGive(s_caller);
            }
        }
    }
    TaskHandle_t caller = s_caller;
    s_worker = NULL;
    if (caller) {
        xTaskNotifyGive(caller);
    }
    vTaskDelete(NULL);
}

esp_err_t kt_dual_start(void) {
    if (s_worker != NULL) {
        return ESP_OK;
    }
    s_caller = xTaskGetCurrentTaskHandle();
    atomic_store_explicit(&s_state, 0, memory_order_relaxed);
    const BaseType_t ok = xTaskCreatePinnedToCore(
        worker_task, "kt_sound", 6144, NULL, 10, &s_worker, 1);
    if (ok != pdPASS || s_worker == NULL) {
        s_worker = NULL;
        ESP_LOGE(TAG, "Failed to create kt_sound worker task on core 1");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void kt_dual_stop(void) {
    if (s_worker == NULL) {
        return;
    }
    s_caller = xTaskGetCurrentTaskHandle();
    atomic_store_explicit(&s_state, 2, memory_order_release);
    xTaskNotifyGive(s_worker);
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    s_caller = NULL;
}

void kt_fork(void (*j)(void *), void *a) {
    s_caller = xTaskGetCurrentTaskHandle();
    s_job = j;
    s_arg = a;
    atomic_store_explicit(&s_state, 1, memory_order_release);
    xTaskNotifyGive(s_worker);
}

void kt_join(void) {
    while (atomic_load_explicit(&s_state, memory_order_acquire) != 0) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}
