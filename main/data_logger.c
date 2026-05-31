#include "data_logger.h"
#include "sensor.h"
#include "fan.h"
#include "peltier.h"
#include "config.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>
#include <time.h>

static const char *TAG = "data_logger";

// Ring buffer in RAM
static data_point_t s_ring_buffer[DATA_POINTS_MAX];
static volatile uint16_t s_ring_index = 0;  // Current write position
static volatile bool s_initialized = false;
static volatile uint32_t s_log_interval_ms = DATA_LOGGER_INTERVAL_MS;  // Configurable interval
static SemaphoreHandle_t s_logger_mutex = NULL;

void data_logger_init(void) {
    // Clear ring buffer
    memset(s_ring_buffer, 0, sizeof(s_ring_buffer));
    s_ring_index = 0;
    s_logger_mutex = xSemaphoreCreateMutex();
    s_initialized = true;
    
    ESP_LOGI(TAG, "Data logger initialized: %d points, %d KB RAM", 
             DATA_POINTS_MAX, 
             (sizeof(data_point_t) * DATA_POINTS_MAX) / 1024);
}

void task_data_logger(void *pvParameters) {
    (void)pvParameters;
    
    ESP_LOGI(TAG, "Data logger task started");
    
    while (1) {
        if (!s_initialized) {
            vTaskDelay(pdMS_TO_TICKS(DATA_LOGGER_INTERVAL_MS));
            continue;
        }
        
        // Get current sensor data
        sensor_data_t sd = sensor_get_data();
        
        // Get current fan and peltier status
        uint8_t fan_duty = fan_get_duty();
        bool peltier_on = peltier_is_on();
        
        // Use real Unix timestamp from system time
        time_t now;
        time(&now);
        uint32_t unix_timestamp = (uint32_t)now;
        
        // Create data point
        data_point_t point = {
            .timestamp = unix_timestamp,  // Real Unix timestamp
            .temp_indoor = sd.indoor_valid ? sd.temp_indoor : 0.0f,
            .temp_heatsink = sd.heatsink_valid ? sd.temp_heatsink : 0.0f,
            .fan_duty = fan_duty,
            .peltier_on = peltier_on
        };
        
        // Write to ring buffer (protected)
        if (s_logger_mutex) xSemaphoreTake(s_logger_mutex, portMAX_DELAY);
        s_ring_buffer[s_ring_index] = point;
        
        // Increment index with wrap-around
        s_ring_index = (s_ring_index + 1) % DATA_POINTS_MAX;
        if (s_logger_mutex) xSemaphoreGive(s_logger_mutex);
        
        ESP_LOGD(TAG, "Logged: t_ind=%.1f, t_heat=%.1f, fan=%u, peltier=%d (index=%u)",
                 point.temp_indoor, point.temp_heatsink, point.fan_duty, 
                 point.peltier_on, s_ring_index);
        
        vTaskDelay(pdMS_TO_TICKS(s_log_interval_ms));
    }
}

const data_point_t* data_logger_get_data(uint16_t *count) {
    // Statischer Puffer für sortierte Daten
    static data_point_t s_sorted_buffer[DATA_POINTS_MAX];
    
    if (s_logger_mutex) xSemaphoreTake(s_logger_mutex, portMAX_DELAY);
    // Daten chronologisch sortieren: von s_ring_index bis Ende, dann von Anfang bis s_ring_index-1
    uint16_t idx = s_ring_index;
    for (int i = 0; i < DATA_POINTS_MAX; i++) {
        int src_index = (idx + i) % DATA_POINTS_MAX;
        s_sorted_buffer[i] = s_ring_buffer[src_index];
    }
    if (s_logger_mutex) xSemaphoreGive(s_logger_mutex);
    
    *count = DATA_POINTS_MAX;
    return s_sorted_buffer;
}

data_point_t data_logger_get_latest(void) {
    data_point_t result;
    if (s_logger_mutex) xSemaphoreTake(s_logger_mutex, portMAX_DELAY);
    if (s_ring_index == 0) {
        result = s_ring_buffer[DATA_POINTS_MAX - 1];
    } else {
        result = s_ring_buffer[s_ring_index - 1];
    }
    if (s_logger_mutex) xSemaphoreGive(s_logger_mutex);
    return result;
}

void data_logger_set_interval(uint32_t interval_ms) {
    if (interval_ms < 1000) interval_ms = 1000;  // Minimum 1 second
    if (interval_ms > 3600000) interval_ms = 3600000;  // Maximum 1 hour
    s_log_interval_ms = interval_ms;
    ESP_LOGI(TAG, "Logging interval set to %lu ms", interval_ms);
}

uint32_t data_logger_get_interval(void) {
    return s_log_interval_ms;
}

// Save graph data to NVS
void data_logger_save_to_nvs(void) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS for saving graph data");
        return;
    }

    // Save data points as binary blob
    err = nvs_set_blob(handle, NVS_KEY_GRAPH_DATA, s_ring_buffer, sizeof(s_ring_buffer));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save graph data to NVS");
        nvs_close(handle);
        return;
    }

    err = nvs_commit(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to commit graph data to NVS");
    } else {
        ESP_LOGI(TAG, "Graph data saved to NVS (%u points)", DATA_POINTS_MAX);
    }

    nvs_close(handle);
}

// Load graph data from NVS
void data_logger_load_from_nvs(void) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "No graph data in NVS (first boot or not saved)");
        return;
    }

    size_t required_size = sizeof(s_ring_buffer);
    err = nvs_get_blob(handle, NVS_KEY_GRAPH_DATA, s_ring_buffer, &required_size);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to load graph data from NVS");
        nvs_close(handle);
        return;
    }

    if (required_size != sizeof(s_ring_buffer)) {
        ESP_LOGW(TAG, "Graph data size mismatch in NVS, using defaults");
        memset(s_ring_buffer, 0, sizeof(s_ring_buffer));
    } else {
        ESP_LOGI(TAG, "Graph data loaded from NVS (%u points)", DATA_POINTS_MAX);
    }

    nvs_close(handle);
}
