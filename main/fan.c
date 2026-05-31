#include "fan.h"
#include "config.h"
#include "sensor.h"
#include "peltier.h"
#include "scheduler.h"
#include "nvs_config.h"
#include "data_logger.h"
#include "energy_tracker.h"
#include "driver/ledc.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <time.h>
#include <math.h>

static const char *TAG = "fan";
static uint8_t s_current_duty = 0;
static bool s_was_active = false;  // Track previous active state for NVS save
static bool s_peltier_main_was_on = false;  // Track Peltier main state for NVS save
static volatile bool s_emergency_fan = false;  // Emergency fan override (3x button press)

// ===== Energy Consumption Tracking =====
static uint32_t s_peltier_run_time_sec = 0;  // Total Peltier run time in seconds
static float s_last_energy_wh = 0.0f;  // Last saved energy value (for change detection)

// ===== Fan Control Parameters =====
#define FAN_START_DUTY_WHEN_PELTIER_ON  127.0f  // 50% PWM when Peltier turns on (under 70%)
#define FAN_COOLDOWN_DUTY              102.0f  // 40% PWM during cooldown
#define FAN_COOLDOWN_TEMP              30.0f   // Cooldown until heatsink temp <= 30°C

// RPM measurement variables
static volatile uint32_t s_tacho_pulses = 0;
static volatile uint32_t s_tacho_interrupts = 0;  // Total interrupt count for debug
static uint16_t s_current_rpm = 0;
static uint64_t s_last_rpm_time = 0;
static volatile uint64_t s_last_pulse_time = 0;
static portMUX_TYPE s_tacho_spinlock = portMUX_INITIALIZER_UNLOCKED;
#define TACHO_PULSES_PER_REV 2  // Standard Noctua: 2 pulses per revolution
#define RPM_UPDATE_INTERVAL_MS 1000  // Update RPM every second
#define TACHO_DEBOUNCE_US 100  // 100us debounce to filter noise
#define TACHO_ENABLED true  // Enabled - Tacho connected

// Tacho interrupt handler with debounce
static void IRAM_ATTR tacho_isr_handler(void* arg) {
    portENTER_CRITICAL_ISR(&s_tacho_spinlock);
    s_tacho_interrupts++;
    uint64_t now = esp_timer_get_time();
    if (now - s_last_pulse_time > TACHO_DEBOUNCE_US) {
        s_tacho_pulses++;
        s_last_pulse_time = now;
    }
    portEXIT_CRITICAL_ISR(&s_tacho_spinlock);
}

void fan_init(void) {
    // Init LEDC for fan PWM
    ledc_timer_config_t timer_conf = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = FAN_PWM_TIMER,
        .freq_hz = FAN_PWM_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&timer_conf);

    ledc_channel_config_t ledc_conf = {
        .channel = FAN_PWM_CHANNEL,
        .duty = 0,
        .gpio_num = GPIO_FAN_PWM,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_sel = FAN_PWM_TIMER,
    };
    ledc_channel_config(&ledc_conf);

    // Initialize last energy value with loaded value
    app_config_t *cfg = nvs_config_get();
    s_last_energy_wh = cfg->energy_wh;

#if TACHO_ENABLED
    // Configure tacho GPIO for interrupt with pull-up (Noctua is open-collector)
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << GPIO_FAN_TACHO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE,  // Trigger on both edges
    };
    gpio_config(&io_conf);
    esp_err_t isr_err = gpio_install_isr_service(0);
    if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Failed to install ISR service: %s", esp_err_to_name(isr_err));
    }
    gpio_isr_handler_add(GPIO_FAN_TACHO, tacho_isr_handler, NULL);
    ESP_LOGI(TAG, "Tacho interrupt installed on GPIO %d", GPIO_FAN_TACHO);

    ESP_LOGI(TAG, "Fan PWM initialized on GPIO %d (25kHz), Tacho on GPIO %d (pull-up, anyedge)", GPIO_FAN_PWM, GPIO_FAN_TACHO);
#else
    ESP_LOGI(TAG, "Fan PWM initialized on GPIO %d (25kHz), Tacho DISABLED (hardware not connected)", GPIO_FAN_PWM);
#endif
}

void fan_set_duty(uint8_t duty) {
    s_current_duty = duty;

    // Invert PWM for NPN transistor (if enabled)
    uint32_t actual_duty = FAN_PWM_INVERTED ? (255 - duty) : duty;

    ledc_set_duty(LEDC_LOW_SPEED_MODE, FAN_PWM_CHANNEL, actual_duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, FAN_PWM_CHANNEL);
}

uint8_t fan_get_duty(void) {
    return s_current_duty;
}

uint16_t fan_get_rpm(void) {
    return s_current_rpm;
}

void fan_set_emergency(bool active) {
    s_emergency_fan = active;
    if (active) {
        fan_set_duty(255);
    }
}

bool fan_get_emergency(void) {
    return s_emergency_fan;
}

// Aktualisiere Tages-/Wochen-/Monats-Statistiken basierend auf Datum
static void update_energy_stats(float energy_increment) {
    nvs_config_lock();
    app_config_t *cfg = nvs_config_get();
    
    // Hole aktuelle Zeit
    time_t now = 0;
    struct tm timeinfo = {0};
    time(&now);
    localtime_r(&now, &timeinfo);
    
    // Berechne aktuelles Datum als YYYYMMDD
    uint32_t current_date = (timeinfo.tm_year + 1900) * 10000 + 
                           (timeinfo.tm_mon + 1) * 100 + 
                           timeinfo.tm_mday;
    
    // Berechne Kalenderwoche (0-53)
    char week_buf[8];
    strftime(week_buf, sizeof(week_buf), "%W", &timeinfo);
    uint8_t current_week = atoi(week_buf);
    
    // Wenn Datum geändert hat → Tageszähler zurücksetzen
    if (cfg->last_date != 0 && current_date != cfg->last_date) {
        // Prüfe ob sich Woche geändert hat
        if (current_week != cfg->last_week) {
            cfg->energy_week = 0.0f;
            ESP_LOGI(TAG, "New week (%u) - weekly energy reset", current_week);
        }
        
        // Prüfe ob sich Monat geändert hat
        if (timeinfo.tm_mon != cfg->last_month) {
            cfg->energy_month = 0.0f;
            ESP_LOGI(TAG, "New month (%u) - monthly energy reset", timeinfo.tm_mon);
        }
        
        cfg->energy_day = 0.0f;
        ESP_LOGI(TAG, "New day - daily energy reset");
    }
    
    // Beim ersten Start (nach NVS-Laden) prüfe ob Woche/Monat zurückgesetzt werden muss
    // Nur wenn gespeicherte Woche/Monat ungleich aktuelle Woche/Monat
    if (cfg->last_date == 0 && cfg->last_week != 0) {
        // Erster Start nach NVS-Reset, aber Woche war schon gespeichert
        if (current_week != cfg->last_week) {
            cfg->energy_week = 0.0f;
            ESP_LOGI(TAG, "First start - week changed from %u to %u, reset", cfg->last_week, current_week);
        }
        
        if (timeinfo.tm_mon != cfg->last_month) {
            cfg->energy_month = 0.0f;
            ESP_LOGI(TAG, "First start - month changed from %u to %u, reset", cfg->last_month, timeinfo.tm_mon);
        }
    }
    
    // Speichere aktuelle Woche und Monat
    cfg->last_week = current_week;
    cfg->last_month = timeinfo.tm_mon;
    
    // Aktualisiere alle Zähler
    cfg->energy_wh += energy_increment;
    cfg->energy_day += energy_increment;
    cfg->energy_week += energy_increment;
    cfg->energy_month += energy_increment;
    cfg->last_date = current_date;
    nvs_config_unlock();
}

void task_fan(void *pvParameters) {
    (void)pvParameters;

#if TACHO_ENABLED
    s_last_rpm_time = esp_timer_get_time() / 1000;  // Initial time
#endif

    while (1) {
        sensor_data_t sd = sensor_get_data();
        app_config_t *cfg = nvs_config_get();

        // Update RPM calculation every second (disabled due to hardware not connected)
#if TACHO_ENABLED
        uint64_t current_time = esp_timer_get_time() / 1000;  // milliseconds
        if (current_time - s_last_rpm_time >= RPM_UPDATE_INTERVAL_MS) {
            portENTER_CRITICAL(&s_tacho_spinlock);
            uint32_t pulses = s_tacho_pulses;
            s_tacho_pulses = 0;
            s_tacho_interrupts = 0;
            portEXIT_CRITICAL(&s_tacho_spinlock);
            uint64_t time_diff_ms = current_time - s_last_rpm_time;
            s_last_rpm_time = current_time;

            // RPM = (pulses * 60000 * calibration_factor) / (time_ms * pulses_per_rev)
            if (time_diff_ms > 0) {
                s_current_rpm = (uint16_t)(((pulses * 60000UL) * RPM_CALIBRATION_FACTOR) / (time_diff_ms * TACHO_PULSES_PER_REV));
            } else {
                s_current_rpm = 0;
            }
        }
#else
        s_current_rpm = 0;  // Tacho disabled - always return 0
#endif

        bool active = scheduler_is_active();

        // Save graph data when transitioning from active to inactive
        if (s_was_active && !active) {
            data_logger_save_to_nvs();
            ESP_LOGI(TAG, "Graph data saved to NVS on shutdown");
        }
        s_was_active = active;

        // ---- Emergency mode: sensor errors → fan 50%, peltier off ----
        // Lüfter auf 50% für 5 Minuten oder bis Sensoren wieder arbeiten
        if (sensor_get_emergency_mode()) {
            peltier_off();
            peltier_autoduty_stop();  // Auto-Duty stoppen
            fan_set_duty(128);        // Lüfter auf 50% (128 von 255)
            ESP_LOGW(TAG, "EMERGENCY MODE: Fan 50%%, Peltier off, Auto-Duty stopped (sensor errors)");
            vTaskDelay(pdMS_TO_TICKS(5000));  // 5 Sekunden Pause (wird in Schleife wiederholt)
            continue;
        }

        // ---- System inactive or no heatsink sensor: everything off ----
        // Peltier MUSS sofort ausgeschaltet werden bei inaktivem System
        bool peltier_main_state = false;  // Standard: inaktiv
        if (active) {
            peltier_main_state = peltier_get_main_state();  // Nur wenn aktiv
        }
        
        if (!active || !sd.heatsink_valid) {
            peltier_off();  // Peltier sofort ausschalten
            peltier_autoduty_stop();  // Auto-Duty stoppen
            
            // Lüfter für Cooldown weiterlaufen lassen bis Kühlblocktemp <= 30°C
            if (sd.heatsink_valid && sd.temp_heatsink > FAN_COOLDOWN_TEMP) {
                fan_set_duty((uint8_t)FAN_COOLDOWN_DUTY);  // 40% für Cooldown
                ESP_LOGW(TAG, "System inactive/invalid sensor: Peltier OFF, Fan cooldown at %.1f°C (target %.1f°C)", sd.temp_heatsink, FAN_COOLDOWN_TEMP);
            } else {
                fan_set_duty(0);  // Kühlblocktemp <= 30°C → Lüfter aus
                ESP_LOGW(TAG, "System inactive/invalid sensor: Peltier OFF, Fan OFF (heatsink %.1f°C <= %.1f°C)", sd.temp_heatsink, FAN_COOLDOWN_TEMP);
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        // ---- Safety: heatsink over max → emergency cutoff ----
        if (sd.temp_heatsink >= cfg->temp_heatsink_max) {
            peltier_off();
            peltier_autoduty_stop();  // Auto-Duty stoppen
            fan_set_duty(255);
            ESP_LOGW(TAG, "SAFETY: Heatsink %.1f°C >= max %.1f°C, Auto-Duty stopped",
                     sd.temp_heatsink, cfg->temp_heatsink_max);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        // ---- Safety: RPM check (fan failure detection) ----
#if TACHO_ENABLED
        if (s_current_duty > 127 && s_current_rpm == 0) {
            // Fan should be running (>50% PWM) but RPM = 0 → fan failure
            peltier_off();
            peltier_autoduty_stop();  // Auto-Duty stoppen
            fan_set_duty(255);  // Keep fan at 100% to try to restart
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;  // Skip normal PID loop
        }
#endif

        // ---- Peltier: digital on/off based on indoor temperature range ----
        // peltier_main_state wurde bereits oben abgerufen

        if (sd.indoor_valid) {
            // Hysterese: Nur schalten wenn Schwellwerte überschritten werden
            if (!peltier_main_state && sd.temp_indoor >= cfg->temp_peltier_on) {
                // Peltier ist AUS und obere Schwelle erreicht → AN
                peltier_main_state = true;
            } else if (peltier_main_state && sd.temp_indoor <= cfg->temp_peltier_off) {
                // Peltier ist AN und untere Schwelle erreicht → AUS
                peltier_main_state = false;
            }
            // Dazwischen: Zustand beibehalten
            ESP_LOGD(TAG, "Peltier: indoor=%.1f, on=%.1f, off=%.1f, main_state=%d",
                     sd.temp_indoor, cfg->temp_peltier_on, cfg->temp_peltier_off, peltier_main_state);
        } else {
            ESP_LOGW(TAG, "Peltier: indoor sensor invalid");
        }

        // Hauptzustand an peltier-Modul übergeben (steuert PWM-Timer-Chain)
        peltier_set_main_state(peltier_main_state);

        // ---- Energy Tracker Session-Tracking ----
        // Session starten, wenn main_state von false auf true wechselt
        if (!s_peltier_main_was_on && peltier_main_state) {
            energy_tracker_start_session();
        }
        // Session stoppen, wenn main_state von true auf false wechselt
        else if (s_peltier_main_was_on && !peltier_main_state) {
            energy_tracker_stop_session();
        }
        // Energie während aktiver Session aktualisieren
        if (energy_tracker_is_tracking()) {
            energy_tracker_update_energy(peltier_get_duty());
        }

        // ---- Energy Consumption Calculation ----
        if (peltier_main_state) {
            s_peltier_run_time_sec++;  // Increment run time
        }

        // Calculate energy increment for this interval (1 second)
        float current_duty_pct = (float)peltier_get_duty();
        float energy_increment = (1.0f / 3600.0f) * PELTIER_POWER * (current_duty_pct / 100.0f);  // Wh per second, scaled by duty
        if (peltier_main_state) {
            update_energy_stats(energy_increment);  // Update stats only when Peltier is on
        }

        // Save energy data only when Peltier main state turns OFF and value changed
        if (s_peltier_main_was_on && !peltier_main_state) {
            cfg = nvs_config_get();
            bool energy_changed = fabs(cfg->energy_wh - s_last_energy_wh) > 0.1f;  // Changed by >0.1 Wh

            if (energy_changed) {
                nvs_config_save_energy();
                s_last_energy_wh = cfg->energy_wh;
                ESP_LOGI(TAG, "Energy saved on Peltier main OFF: %.2f Wh", cfg->energy_wh);
            }
        }

        // Track previous main state
        s_peltier_main_was_on = peltier_main_state;

        // ---- Lüftersteuerung: IMMER temperaturgesteuert (unabhängig von Peltier) ----
        float fan_output = 0.0f;
        float fan_output_percent = 0.0f;

        if (sd.heatsink_valid) {
            // Sicherheits-Kaskade für Überhitzungsschutz (IMMER aktiv)
            if (sd.temp_heatsink >= cfg->temp_heatsink_max) {
                // Kritische Überhitzung → 100%
                fan_output_percent = 100.0f;
                ESP_LOGW(TAG, "SAFETY: Heatsink %.1f°C >= max %.1f°C → Fan 100%%", sd.temp_heatsink, cfg->temp_heatsink_max);
            } else if (sd.temp_heatsink >= 48.0f) {
                // Warnstufe 1 → 80%
                fan_output_percent = 80.0f;
                ESP_LOGW(TAG, "WARNING: Heatsink %.1f°C >= 48°C → Fan 80%%", sd.temp_heatsink);
            } else if (sd.temp_heatsink >= 45.0f) {
                // Warnstufe 2 → 60%
                fan_output_percent = 60.0f;
                ESP_LOGI(TAG, "Heatsink %.1f°C >= 45°C → Fan 60%%", sd.temp_heatsink);
            } else if (sd.temp_heatsink >= 40.0f) {
                // Warnstufe 3 → 50%
                fan_output_percent = 50.0f;
                ESP_LOGI(TAG, "Heatsink %.1f°C >= 40°C → Fan 50%%", sd.temp_heatsink);
            } else if (peltier_main_state) {
                // Normaler Betrieb mit Peltier AN → Temperaturgesteuerte Regelung
                float error = sd.temp_heatsink - cfg->temp_heatsink_target;
                float temp_diff_to_max = cfg->temp_heatsink_max - sd.temp_heatsink;

                fan_output_percent = 50.0f;  // Basis-Duty

                // Bis 3 Grad unter max: Linear bis 70%
                if (temp_diff_to_max > 3.0f) {
                    // Linearer Bereich: 50% + (error * 15%) pro °C
                    fan_output_percent = 50.0f + (error * 15.0f);
                    if (fan_output_percent > 70.0f) fan_output_percent = 70.0f;
                } else {
                    // Exponentieller Bereich bei Temperaturen nahe max
                    float exp_factor = expf((3.0f - temp_diff_to_max) * 0.6f);
                    fan_output_percent = 70.0f * exp_factor;
                    if (fan_output_percent > 100.0f) fan_output_percent = 100.0f;
                }

                // Clamp zwischen 40% und 100%
                if (fan_output_percent < 40.0f) fan_output_percent = 40.0f;
            } else {
                // Peltier AUS → Cooldown bis 30°C
                if (sd.temp_heatsink > FAN_COOLDOWN_TEMP) {
                    fan_output_percent = 40.0f;  // Cooldown-Duty
                } else {
                    fan_output_percent = 0.0f;  // Kühlblocktemp <= 30°C → Lüfter aus
                }
            }

            fan_output = fan_output_percent * 2.55f;  // 0-100% → 0-255
        } else {
            // Sensor ungültig → Lüfter aus
            fan_output = 0.0f;
        }

        // Clamp output
        if (fan_output > 255.0f) {
            fan_output = 255.0f;
        } else if (fan_output < 0.0f) {
            fan_output = 0.0f;
        }

        // RPM Feedback: Increase PWM if RPM is lower than expected
#if TACHO_ENABLED
        uint16_t expected_rpm = (uint16_t)((fan_output / 255.0f) * 1700.0f);
        if (s_current_rpm > 0 && s_current_rpm < expected_rpm * 0.8f && fan_output < 250.0f) {
            fan_output *= 1.1f;
        }
#endif

        // Emergency fan override: keep at 100% regardless of calculation
        // Auto-reset emergency when Peltier is off (no need for cooling override)
        if (s_emergency_fan) {
            if (peltier_main_state) {
                fan_output = 255.0f;
            } else {
                s_emergency_fan = false;
                ESP_LOGI(TAG, "Emergency fan auto-reset: Peltier is OFF");
            }
        }

        fan_set_duty((uint8_t)fan_output);

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
