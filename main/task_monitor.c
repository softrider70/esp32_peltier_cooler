#include "task_monitor.h"
#include "nvs_config.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "task_monitor";

// Task-Handles für Stack-Überwachung
typedef struct {
    char name[16];
    TaskHandle_t handle;
    uint32_t stack_size;
} monitored_task_t;

static monitored_task_t s_monitored_tasks[16];
static uint8_t s_monitored_task_count = 0;

// Globale Statistiken
static system_stat_t s_system_stats = {0};

// NVS-Keys für Stack-Monitoring
#define NVS_KEY_MAX_STACK_USAGE "max_stack_usage"

// Task registrieren
void task_monitor_register_task(const char *name, TaskHandle_t handle, uint32_t stack_size) {
    if (s_monitored_task_count >= 16) {
        ESP_LOGW(TAG, "Max monitored tasks reached, ignoring: %s", name);
        return;
    }
    
    strncpy(s_monitored_tasks[s_monitored_task_count].name, name, 15);
    s_monitored_tasks[s_monitored_task_count].name[15] = '\0';
    s_monitored_tasks[s_monitored_task_count].handle = handle;
    s_monitored_tasks[s_monitored_task_count].stack_size = stack_size;
    s_monitored_task_count++;
    
    ESP_LOGI(TAG, "Registered task for monitoring: %s (stack: %lu bytes)", name, stack_size);
}

// Task-Statistiken sammeln mit Stack-Usage
static void collect_task_stats(void) {
    // Heap-Informationen
    s_system_stats.free_heap = esp_get_free_heap_size();
    s_system_stats.min_free_heap = esp_get_minimum_free_heap_size();
    
    // Stack-Usage für registrierte Tasks messen
    s_system_stats.task_count = s_monitored_task_count;
    uint8_t max_usage_pct = 0;
    
    for (uint8_t i = 0; i < s_monitored_task_count; i++) {
        if (s_monitored_tasks[i].handle != NULL) {
            // Stack-High-Water-Mark abrufen
            UBaseType_t stack_high_water = uxTaskGetStackHighWaterMark(s_monitored_tasks[i].handle);
            uint32_t stack_size = s_monitored_tasks[i].stack_size;
            
            // Task-Name kopieren
            strncpy(s_system_stats.tasks[i].name, s_monitored_tasks[i].name, 16);
            s_system_stats.tasks[i].name[15] = '\0';
            
            // Stack-Size und High-Water-Mark
            s_system_stats.tasks[i].stack_size = stack_size;
            s_system_stats.tasks[i].stack_high_water = stack_high_water;
            
            // Stack-Usage in Prozent berechnen
            if (stack_size > 0) {
                uint8_t usage_pct = (uint8_t)(((stack_size - stack_high_water) * 100) / stack_size);
                if (usage_pct > max_usage_pct) {
                    max_usage_pct = usage_pct;
                }
                s_system_stats.tasks[i].stack_warning = (usage_pct > 80);
            }
        }
    }
    
    // In 5% Schritten runden
    s_system_stats.max_stack_usage_pct = (max_usage_pct / 5) * 5;
    
    // Nur speichern wenn sich geändert hat (NVS-Last reduzieren)
    static uint8_t last_saved_usage = 0;
    if (s_system_stats.max_stack_usage_pct != last_saved_usage) {
        nvs_config_set_u8(NVS_KEY_MAX_STACK_USAGE, s_system_stats.max_stack_usage_pct);
        last_saved_usage = s_system_stats.max_stack_usage_pct;
        ESP_LOGI(TAG, "Max stack usage updated: %d%%", s_system_stats.max_stack_usage_pct);
    }
    
    // Warnung: Heap < 10KB
    if (s_system_stats.free_heap < 10240) {
        ESP_LOGE(TAG, "Low heap: %lu bytes", s_system_stats.free_heap);
    }
    
    // Warnung: Max-Stack-Usage > 80%
    if (s_system_stats.max_stack_usage_pct > 80) {
        ESP_LOGW(TAG, "High stack usage: %d%%", s_system_stats.max_stack_usage_pct);
    }
    
    ESP_LOGI(TAG, "Free Heap: %lu bytes, Min Free Heap: %lu bytes, Max Stack: %d%%", 
             s_system_stats.free_heap, s_system_stats.min_free_heap, s_system_stats.max_stack_usage_pct);
}

void task_monitor_init(void) {
    ESP_LOGI(TAG, "=== task_monitor_init() ===");
    memset(&s_system_stats, 0, sizeof(system_stat_t));
}

void task_monitor_start(void) {
    xTaskCreate(task_monitor, "task_monitor", 4096, NULL, 2, NULL);
}

system_stat_t task_monitor_get_stats(void) {
    return s_system_stats;
}

void task_monitor(void *pvParameters) {
    (void)pvParameters;
    ESP_LOGI(TAG, "=== task_monitor() STARTED ===");
    
    // Kurze Verzögerung vor erstem Durchlauf
    vTaskDelay(pdMS_TO_TICKS(2000));
    
    while (1) {
        collect_task_stats();
        
        // Alle 5 Sekunden Statistiken sammeln
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}
