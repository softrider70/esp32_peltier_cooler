#include "scheduler.h"
#include "config.h"
#include "nvs_config.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <time.h>
#include <sys/time.h>

static const char *TAG = "scheduler";
static bool s_active = false;
static bool s_time_synced = false;

// NTP-Callback für Status-Updates
static void time_sync_notification_cb(struct timeval *tv) {
    s_time_synced = true;
    ESP_LOGI(TAG, "NTP time synchronized: %ld.%06ld UTC", tv->tv_sec, tv->tv_usec);
}

void scheduler_init(void) {
    // Configure SNTP for time sync mit mehreren Servern (Fallback)
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");      // Primary
    esp_sntp_setservername(1, "time.google.com");   // Fallback 1
    esp_sntp_setservername(2, "time.cloudflare.com"); // Fallback 2
    esp_sntp_set_time_sync_notification_cb(time_sync_notification_cb);
    esp_sntp_init();

    ESP_LOGI(TAG, "SNTP initialized with multiple servers, waiting for time sync");
}

static bool check_time_window(void) {
    time_t now;
    struct tm timeinfo;
    time(&now);
    localtime_r(&now, &timeinfo);

    // Check if time is valid (year > 2020)
    if (timeinfo.tm_year < (2020 - 1900)) {
        if (!s_time_synced) {
            return false;  // Default to inactive until time is synced (safety)
        }
        return s_active;  // Keep last state
    }
    s_time_synced = true;

    app_config_t *cfg = nvs_config_get();
    uint16_t current_minute = timeinfo.tm_hour * 60 + timeinfo.tm_min;

    // tm_wday: 0=Sunday, 1=Monday, ..., 6=Saturday
    // Map to array index: 0=Monday, 1=Tuesday, ..., 6=Sunday
    int day_index = (timeinfo.tm_wday + 6) % 7;
    
    uint16_t on_minute = cfg->sched_on[day_index];
    uint16_t off_minute = cfg->sched_off[day_index];

    // Handle overnight schedules (off < on means crossing midnight)
    if (on_minute <= off_minute) {
        return (current_minute >= on_minute && current_minute < off_minute);
    } else {
        return (current_minute >= on_minute || current_minute < off_minute);
    }
}

bool scheduler_is_active(void) {
    return s_active;
}

void task_scheduler(void *pvParameters) {
    (void)pvParameters;

    // Set timezone to CET/CEST
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();

    while (1) {
        s_active = check_time_window();
        ESP_LOGD(TAG, "Scheduler active: %s", s_active ? "YES" : "NO");
        vTaskDelay(pdMS_TO_TICKS(30000));  // Check every 30 seconds
    }
}
