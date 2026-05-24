#include "config.h"
#include "nvs_config.h"
#include "wifi.h"
#include "sensor.h"
#include "fan.h"
#include "peltier.h"
#include "webserver.h"
#include "scheduler.h"
#include "energy_tracker.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "ota.h"
#include "data_logger.h"
#include "task_monitor.h"

static const char *TAG = "main";

// Reset button monitoring task
void reset_button_task(void *pvParameters) {
    (void)pvParameters;

    // Configure reset button (GPIO0 = BOOT button)
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << GPIO_RESET_BUTTON),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);

    ESP_LOGI(TAG, "Reset button monitoring started (GPIO %d): Short press = ESP32 reset, Long press = WiFi reset, 3x press = Emergency Fan (100%%)", GPIO_RESET_BUTTON);

    uint64_t press_start_time = 0;
    bool button_pressed = false;
    
    // Notabschaltung: 3x kurzer Druck innerhalb von 2 Sekunden
    int press_count = 0;
    uint64_t last_press_time = 0;
    bool emergency_fan_active = false;

    while (1) {
        int button_level = gpio_get_level(GPIO_RESET_BUTTON);
        uint64_t current_time = esp_timer_get_time() / 1000;  // ms

        if (button_level == 0) {  // Button pressed (active low)
            if (!button_pressed) {
                press_start_time = current_time;
                button_pressed = true;
                ESP_LOGI(TAG, "Reset button pressed");
            } else if (current_time - press_start_time >= RESET_BUTTON_HOLD_MS) {
                // Button held for 3 seconds → reset WiFi
                ESP_LOGW(TAG, "Reset button held for %d ms → resetting WiFi credentials", RESET_BUTTON_HOLD_MS);
                wifi_reset_credentials();

                // Wait for button release
                while (gpio_get_level(GPIO_RESET_BUTTON) == 0) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
                button_pressed = false;
            }
        } else {
            // Button released
            if (button_pressed) {
                uint64_t press_duration = current_time - press_start_time;
                if (press_duration < RESET_BUTTON_HOLD_MS && press_duration >= 100) {
                    // Short press (100ms to 3s)
                    press_count++;
                    ESP_LOGI(TAG, "Reset button short press #%d (%llu ms)", press_count, press_duration);
                    
                    // Prüfe auf 3x kurzer Druck innerhalb von 2 Sekunden
                    if (current_time - last_press_time < 2000) {
                        if (press_count >= 3) {
                            // Notabschaltung: Lüfter 100% bei Peltier AN
                            if (peltier_get_main_state()) {
                                emergency_fan_active = !emergency_fan_active;
                                if (emergency_fan_active) {
                                    fan_set_duty(255);
                                    ESP_LOGE(TAG, "EMERGENCY FAN ACTIVATED: Fan 100%% (Peltier ON)");
                                } else {
                                    ESP_LOGI(TAG, "EMERGENCY FAN DEACTIVATED: Normal operation");
                                }
                            } else {
                                ESP_LOGW(TAG, "Emergency fan ignored: Peltier is OFF");
                            }
                            press_count = 0;
                        }
                    } else {
                        // Zu lange zwischen den Drücken → Counter zurücksetzen
                        press_count = 1;
                    }
                    last_press_time = current_time;
                    
                    if (press_count == 1) {
                        // Erster kurzer Druck → ESP32 reset nach kurzer Verzögerung (wenn nicht 3x)
                        // Aber wir warten erst mal auf weitere Drücke
                        vTaskDelay(pdMS_TO_TICKS(500));
                        if (press_count == 1) {
                            // Nur 1x Druck → ESP32 reset
                            ESP_LOGW(TAG, "Reset button single press → restarting ESP32");
                            esp_restart();
                        }
                    }
                }
                button_pressed = false;
            }
        }

        // Counter zurücksetzen wenn zu lange kein Druck
        if (current_time - last_press_time > 2000 && press_count > 0) {
            press_count = 0;
        }

        vTaskDelay(pdMS_TO_TICKS(100));  // Check every 100ms
    }
}

void app_main(void) {
    ESP_LOGI(TAG, "=== ESP32 Peltier Cooler Starting ===");

    // 1. Initialize NVS (must be first — WiFi and config depend on it)
    nvs_config_init();
    ESP_LOGI(TAG, "NVS initialized");

    // 1.5. Initialize energy tracker
    energy_tracker_init();
    ESP_LOGI(TAG, "Energy tracker initialized");

    // 2. Initialize hardware
    sensor_init();
    fan_init();
    peltier_init();
    ESP_LOGI(TAG, "Hardware initialized");

    // 2.1. Enable PWM if configured
    app_config_t *cfg_pwm = nvs_config_get();
    peltier_pwm_enable(true);  // PWM immer aktivieren
    
    // Auto-Duty nur starten, wenn in Config aktiviert
    ESP_LOGI(TAG, "Auto-Duty config check: auto_duty_en=%s", cfg_pwm->auto_duty_en ? "true" : "false");
    if (cfg_pwm->auto_duty_en) {
        peltier_autoduty_start();
        ESP_LOGI(TAG, "Auto-Duty enabled in config, started");
    } else {
        // Sicherstellen dass Auto-Duty deaktiviert ist (Hotfix)
        peltier_autoduty_stop();
        ESP_LOGI(TAG, "Auto-Duty disabled in config, forced stop");
    }

    // 2.5. Initialize data logger (ring buffer)
    data_logger_init();

    // Load graph data from NVS (if available)
    data_logger_load_from_nvs();

    // Load configured logging interval from NVS
    data_logger_set_interval(cfg_pwm->data_log_interval * 1000);  // Convert seconds to ms
    ESP_LOGI(TAG, "Data logger initialized, interval: %d seconds", cfg_pwm->data_log_interval);

    // 3. Initialize WiFi (blocks until connected or AP mode active)
    wifi_init();
    ESP_LOGI(TAG, "WiFi initialized (mode: %s)",
             wifi_is_connected() ? "STA" : "AP");

    // 4. Start webserver (monitoring + config)
    webserver_init();

    // 5. Initialize scheduler (SNTP time sync)
    scheduler_init();

    // 6. Create FreeRTOS tasks
    TaskHandle_t task_sensor_handle = NULL;
    TaskHandle_t task_fan_handle = NULL;
    TaskHandle_t task_scheduler_handle = NULL;
    TaskHandle_t task_data_logger_handle = NULL;
    TaskHandle_t task_reset_btn_handle = NULL;

    xTaskCreate(task_sensor, "sensor", TASK_STACK_SENSOR,
                NULL, TASK_PRIO_SENSOR, &task_sensor_handle);

    xTaskCreate(task_fan, "fan", TASK_STACK_FAN,
                NULL, TASK_PRIO_FAN, &task_fan_handle);

    xTaskCreate(task_scheduler, "scheduler", TASK_STACK_SCHEDULER,
                NULL, TASK_PRIO_SCHEDULER, &task_scheduler_handle);

    xTaskCreate(task_data_logger, "data_logger", 4096,
                NULL, 3, &task_data_logger_handle);

    // 6.5. Initialize task monitor with task handles
    task_monitor_init();
    task_monitor_register_task("sensor", task_sensor_handle, TASK_STACK_SENSOR);
    task_monitor_register_task("fan", task_fan_handle, TASK_STACK_FAN);
    task_monitor_register_task("scheduler", task_scheduler_handle, TASK_STACK_SCHEDULER);
    task_monitor_register_task("data_logger", task_data_logger_handle, 4096);
    task_monitor_start();

    // 5. Start OTA task
    ota_init();

    // 6. Start reset button monitoring task
    xTaskCreate(reset_button_task, "reset_btn", 2048, NULL, 5, &task_reset_btn_handle);
    task_monitor_register_task("reset_btn", task_reset_btn_handle, 2048);

    ESP_LOGI(TAG, "=== System Ready ===");
}
