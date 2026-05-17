#include "webserver.h"
#include "config.h"
#include "wifi.h"
#include "sensor.h"
#include "peltier.h"
#include "fan.h"
#include "data_logger.h"
#include "energy_tracker.h"
#include "nvs_config.h"
#include "scheduler.h"
#include "ota.h"
#include "dsm_uploader.h"
#include "task_monitor.h"
#include "energy_tracker.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "webserver";
static httpd_handle_t s_server = NULL;
static TaskHandle_t s_dns_task = NULL;

// Log Ringpuffer (50 Einträge)
#define LOG_BUFFER_SIZE 50
static char s_log_buffer[LOG_BUFFER_SIZE][256] = {0};
static int s_log_index = 0;
static bool s_log_filled = false;

// Embedded HTML files (linked via CMake EMBED_FILES)
extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_end");
extern const uint8_t captive_html_start[] asm("_binary_captive_html_start");
extern const uint8_t captive_html_end[]   asm("_binary_captive_html_end");

// ===== Handlers =====

static esp_err_t handler_index(httpd_req_t *req) {
    if (wifi_get_mode() == WIFI_MODE_AP) {
        // In AP mode, serve captive portal
        httpd_resp_set_type(req, "text/html");
        httpd_resp_send(req, (const char *)captive_html_start,
                        captive_html_end - captive_html_start);
    } else {
        httpd_resp_set_type(req, "text/html");
        httpd_resp_send(req, (const char *)index_html_start,
                        index_html_end - index_html_start);
    }
    return ESP_OK;
}

static esp_err_t handler_api_status(httpd_req_t *req) {
    sensor_data_t sd = sensor_get_data();
    app_config_t *cfg = nvs_config_get();

    char buf[1024];
    // Get current time
    char time_str[32] = "No time";
    bool time_synced = false;
    time_t now;
    struct tm timeinfo;
    time(&now);
    localtime_r(&now, &timeinfo);
    if (timeinfo.tm_year >= (2020 - 1900)) {
        strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", &timeinfo);
        time_synced = true;
    }

    // Calculate ring buffer duration in hours
    uint32_t interval_ms = data_logger_get_interval();
    uint32_t interval_sec = interval_ms / 1000;
    float duration_hours = (720.0f * interval_sec) / 3600.0f;

    // Calculate costs (30.5 Cent/kWh = 0.305 Euro/kWh)
    float cost_total = cfg->energy_wh * PELTIER_COST_PER_KWH / 1000.0f;
    float cost_day = cfg->energy_day * PELTIER_COST_PER_KWH / 1000.0f;
    float cost_week = cfg->energy_week * PELTIER_COST_PER_KWH / 1000.0f;
    float cost_month = cfg->energy_month * PELTIER_COST_PER_KWH / 1000.0f;
    
    // Calculate current power based on PWM duty
    uint8_t current_duty = peltier_get_duty();
    float current_power = PELTIER_POWER * (current_duty / 100.0f);

    int len = snprintf(buf, sizeof(buf),
        "{\"indoor\":%.1f,\"heatsink\":%.1f,"
        "\"indoor_valid\":%s,\"heatsink_valid\":%s,"
        "\"fan_duty\":%d,\"fan_rpm\":%d,\"peltier_on\":%s,"
        "\"active\":%s,\"emergency\":%s,\"time_synced\":%s,\"time\":\"%s\","
        "\"temp_on\":%.1f,\"temp_off\":%.1f,"
        "\"temp_max\":%.1f,\"temp_target\":%.1f,"
        "\"sched_on\":[%d,%d,%d,%d,%d,%d,%d],"
        "\"sched_off\":[%d,%d,%d,%d,%d,%d,%d],"
        "\"wifi_mode\":\"%s\","
        "\"data_log_interval\":%lu,\"ring_buffer_hours\":%.1f,"
        "\"peltier_pwm_period\":%d,\"peltier_pwm_duty\":%d,\"peltier_power\":%.1f,"
        "\"auto_duty_en\":%s,\"auto_duty_duty\":%d,\"auto_duty_cycle\":%d,"
        "\"auto_duty_countdown\":%d,\"auto_duty_step\":%d,"
        "\"energy_wh\":%.2f,\"energy_day\":%.2f,\"energy_week\":%.2f,\"energy_month\":%.2f,"
        "\"cost_total\":%.2f,\"cost_day\":%.2f,\"cost_week\":%.2f,\"cost_month\":%.2f,"
        "\"build\":%d}",
        sd.temp_indoor, sd.temp_heatsink,
        sd.indoor_valid ? "true" : "false",
        sd.heatsink_valid ? "true" : "false",
        fan_get_duty(), fan_get_rpm(), peltier_get_main_state() ? "true" : "false",
        scheduler_is_active() ? "true" : "false",
        sensor_get_emergency_mode() ? "true" : "false",
        time_synced ? "true" : "false", time_str,
        cfg->temp_peltier_on, cfg->temp_peltier_off,
        cfg->temp_heatsink_max, cfg->temp_heatsink_target,
        cfg->sched_on[0]/60, cfg->sched_on[1]/60, cfg->sched_on[2]/60, cfg->sched_on[3]/60, cfg->sched_on[4]/60, cfg->sched_on[5]/60, cfg->sched_on[6]/60,
        cfg->sched_off[0]/60, cfg->sched_off[1]/60, cfg->sched_off[2]/60, cfg->sched_off[3]/60, cfg->sched_off[4]/60, cfg->sched_off[5]/60, cfg->sched_off[6]/60,
        wifi_is_connected() ? "STA" : "AP",
        interval_sec, duration_hours,
        cfg->peltier_pwm_period, peltier_get_duty(), current_power,  // Aktuelle Leistung
        cfg->auto_duty_en ? "true" : "false", peltier_get_autoduty_duty(), peltier_get_autoduty_cycle(),  // Aktuelle Auto-Duty Werte verwenden
        peltier_get_autoduty_countdown(), peltier_get_autoduty_step(),
        cfg->energy_wh, cfg->energy_day, cfg->energy_week, cfg->energy_month,
        cost_total, cost_day, cost_week, cost_month,
        BUILD_NUMBER);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, len);
    return ESP_OK;
}

static esp_err_t handler_api_tasks(httpd_req_t *req) {
    system_stat_t stats = task_monitor_get_stats();
    
    char buf[2048];
    int len = snprintf(buf, sizeof(buf),
        "{\"free_heap\":%lu,\"min_free_heap\":%lu,\"task_count\":%lu,\"tasks\":[",
        stats.free_heap, stats.min_free_heap, stats.task_count);
    
    // Tasks durchlaufen
    for (uint32_t i = 0; i < stats.task_count; i++) {
        char task_buf[256];
        int task_len = snprintf(task_buf, sizeof(task_buf),
            "%s{\"name\":\"%s\",\"cpu\":%lu,\"stack_free\":%u,\"cpu_warn\":%s,\"stack_warn\":%s}",
            i > 0 ? "," : "",
            stats.tasks[i].name,
            stats.tasks[i].runtime_pct,
            stats.tasks[i].stack_high_water,
            stats.tasks[i].cpu_warning ? "true" : "false",
            stats.tasks[i].stack_warning ? "true" : "false");
        
        if (len + task_len < (int)sizeof(buf)) {
            strcat(buf, task_buf);
            len += task_len;
        }
    }
    
    strcat(buf, "]}");
    len = strlen(buf);
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, len);
    return ESP_OK;
}

static esp_err_t handler_api_config(httpd_req_t *req) {
    char buf[2048];
    int received = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (received <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No data");
        return ESP_FAIL;
    }
    buf[received] = '\0';

    // Simple key=value parsing (URL-encoded form data)
    app_config_t *cfg = nvs_config_get();

    char value[65];

    if (httpd_query_key_value(buf, "temp_on", value, sizeof(value)) == ESP_OK) {
        cfg->temp_peltier_on = strtof(value, NULL);
        ESP_LOGI(TAG, "Config update: temp_peltier_on = %.1f", cfg->temp_peltier_on);
    }
    if (httpd_query_key_value(buf, "temp_off", value, sizeof(value)) == ESP_OK) {
        cfg->temp_peltier_off = strtof(value, NULL);
        ESP_LOGI(TAG, "Config update: temp_peltier_off = %.1f", cfg->temp_peltier_off);
    }
    ESP_LOGI(TAG, "Before save: temp_on=%.1f, temp_off=%.1f", cfg->temp_peltier_on, cfg->temp_peltier_off);
    if (httpd_query_key_value(buf, "temp_max", value, sizeof(value)) == ESP_OK)
        cfg->temp_heatsink_max = strtof(value, NULL);
    if (httpd_query_key_value(buf, "temp_target", value, sizeof(value)) == ESP_OK)
        cfg->temp_heatsink_target = strtof(value, NULL);
    if (httpd_query_key_value(buf, "data_log_interval", value, sizeof(value)) == ESP_OK) {
        cfg->data_log_interval = (uint16_t)atoi(value);
        ESP_LOGI(TAG, "Config update: data_log_interval = %u seconds (raw: %s)", cfg->data_log_interval, value);
        // Sofort an Data Logger übergeben
        data_logger_set_interval(cfg->data_log_interval * 1000);
    }

    // Peltier PWM Parameter
    if (httpd_query_key_value(buf, "peltier_pwm_period", value, sizeof(value)) == ESP_OK) {
        cfg->peltier_pwm_period = (uint16_t)atoi(value);
        ESP_LOGI(TAG, "Config update: peltier_pwm_period = %u seconds (raw: %s)", cfg->peltier_pwm_period, value);
    } else {
        ESP_LOGI(TAG, "Config update: peltier_pwm_period not in request");
    }
    if (httpd_query_key_value(buf, "peltier_pwm_duty", value, sizeof(value)) == ESP_OK) {
        cfg->peltier_pwm_duty = (uint8_t)atoi(value);
        ESP_LOGI(TAG, "Config update: peltier_pwm_duty = %u%% (raw: %s)", cfg->peltier_pwm_duty, value);
    } else {
        ESP_LOGI(TAG, "Config update: peltier_pwm_duty not in request");
    }

    // Auto-Duty Parameter
    if (httpd_query_key_value(buf, "auto_duty_en", value, sizeof(value)) == ESP_OK) {
        cfg->auto_duty_en = (atoi(value) != 0);
        ESP_LOGI(TAG, "Config update: auto_duty_en = %s", cfg->auto_duty_en ? "true" : "false");
        nvs_config_save();
        // Auto-Duty starten oder stoppen
        if (cfg->auto_duty_en) {
            peltier_autoduty_start();
        } else {
            peltier_autoduty_stop();
        }
    }
    if (httpd_query_key_value(buf, "auto_duty_cycle", value, sizeof(value)) == ESP_OK) {
        cfg->auto_duty_cycle = (uint16_t)atoi(value);
        ESP_LOGI(TAG, "Config update: auto_duty_cycle = %u seconds", cfg->auto_duty_cycle);
        // Auto-Duty Cycle zur Laufzeit aktualisieren
        peltier_autoduty_update_cycle(cfg->auto_duty_cycle);
        // Sofort in NVS speichern
        nvs_config_save();
    }

    ESP_LOGI(TAG, "Before nvs_config_save: period=%u, duty=%u",
             cfg->peltier_pwm_period, cfg->peltier_pwm_duty);

    // Parse daily schedule (7 days, 2 values each)
    for (int i = 0; i < 7; i++) {
        char key_on[20], key_off[20];
        snprintf(key_on, sizeof(key_on), "sched_%d_on", i);
        snprintf(key_off, sizeof(key_off), "sched_%d_off", i);
        
        if (httpd_query_key_value(buf, key_on, value, sizeof(value)) == ESP_OK)
            cfg->sched_on[i] = (uint16_t)atoi(value);  // Already in minutes from JS
        if (httpd_query_key_value(buf, key_off, value, sizeof(value)) == ESP_OK)
            cfg->sched_off[i] = (uint16_t)atoi(value);  // Already in minutes from JS
    }

    nvs_config_save();

    // PWM-Duty lokal aktualisieren
    peltier_set_duty(cfg->peltier_pwm_duty);

    ESP_LOGI(TAG, "After save: temp_on=%.1f, temp_off=%.1f", cfg->temp_peltier_on, cfg->temp_peltier_off);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

static esp_err_t handler_api_nvs_save(httpd_req_t *req) {
    nvs_config_save();
    ESP_LOGI(TAG, "Manual NVS save triggered via web");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\",\"msg\":\"NVS saved\"}");
    return ESP_OK;
}

static esp_err_t handler_api_factory_reset(httpd_req_t *req) {
    ESP_LOGW(TAG, "Factory reset triggered via web");
    nvs_config_factory_reset();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\",\"msg\":\"Factory reset completed - ESP32 restarting\"}");
    vTaskDelay(pdMS_TO_TICKS(100));  // Delay um Antwort zu senden
    esp_restart();
    return ESP_OK;
}

static esp_err_t handler_api_reset(httpd_req_t *req) {
    ESP_LOGW(TAG, "System reset triggered via web");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\",\"msg\":\"ESP32 restarting\"}");
    vTaskDelay(pdMS_TO_TICKS(100));  // Delay um Antwort zu senden
    esp_restart();
    return ESP_OK;
}

static esp_err_t handler_api_logs(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");

    char json[16384] = {0};
    int pos = snprintf(json, sizeof(json), "{\"logs\":[");

    int start_idx = s_log_filled ? s_log_index : 0;
    for (int i = 0; i < (s_log_filled ? LOG_BUFFER_SIZE : s_log_index); i++) {
        int idx = (start_idx + i) % LOG_BUFFER_SIZE;
        if (i > 0) pos += snprintf(json + pos, sizeof(json) - pos, ",");
        pos += snprintf(json + pos, sizeof(json) - pos, "\"%s\"", s_log_buffer[idx]);
    }

    snprintf(json + pos, sizeof(json) - pos, "]}");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

static esp_err_t handler_api_wifi(httpd_req_t *req) {
    char buf[256];
    int received = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (received <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No data");
        return ESP_FAIL;
    }
    buf[received] = '\0';

    char ssid[33] = {0};
    char pass[65] = {0};

    httpd_query_key_value(buf, "ssid", ssid, sizeof(ssid));
    httpd_query_key_value(buf, "pass", pass, sizeof(pass));

    if (strlen(ssid) == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "SSID required");
        return ESP_FAIL;
    }

    nvs_config_set_wifi(ssid, pass);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\",\"msg\":\"Restarting WiFi...\"}");

    // Reconnect after short delay
    vTaskDelay(pdMS_TO_TICKS(1000));
    wifi_reconnect_sta();

    return ESP_OK;
}

// ===== OTA Handlers =====

static esp_err_t handler_api_ota(httpd_req_t *req) {
    char buf[300];
    int received = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (received <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No data");
        return ESP_FAIL;
    }
    buf[received] = '\0';

    char url[OTA_URL_MAX_LEN] = {0};
    httpd_query_key_value(buf, "url", url, sizeof(url));
    
    // URL-decode the URL (httpd_query_key_value returns URL-encoded string)
    char decoded[OTA_URL_MAX_LEN] = {0};
    int decoded_len = 0;
    for (int i = 0; url[i] != '\0' && decoded_len < OTA_URL_MAX_LEN - 1; i++) {
        if (url[i] == '%' && url[i+1] != '\0' && url[i+2] != '\0') {
            char hex[3] = {url[i+1], url[i+2], '\0'};
            decoded[decoded_len++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else {
            decoded[decoded_len++] = url[i];
        }
    }
    decoded[decoded_len] = '\0';
    strcpy(url, decoded);  // Copy decoded URL back

    // Save URL if provided
    if (strlen(url) > 0) {
        ota_set_url(url);
    }

    // Start OTA update
    ota_start_update(NULL);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\",\"msg\":\"OTA gestartet\"}");
    return ESP_OK;
}

static esp_err_t handler_api_ota_status(httpd_req_t *req) {
    char buf[256];
    const char *status_str;
    switch (ota_get_status()) {
        case OTA_IN_PROGRESS: status_str = "in_progress"; break;
        case OTA_SUCCESS:     status_str = "success"; break;
        case OTA_FAILED:      status_str = "failed"; break;
        default:              status_str = "idle"; break;
    }

    int len = snprintf(buf, sizeof(buf),
        "{\"status\":\"%s\",\"error\":\"%s\",\"url\":\"%s\"}",
        status_str, ota_get_error(), ota_get_url());

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, len);
    return ESP_OK;
}

// ===== Graph Data Handler =====

static esp_err_t handler_api_graph(httpd_req_t *req) {
    uint16_t count = 0;
    const data_point_t *data = data_logger_get_data(&count);
    
    // Build JSON array (40KB buffer for 720 points ~36KB needed)
    char *json_buf = malloc(40960);
    if (!json_buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_FAIL;
    }
    
    int pos = snprintf(json_buf, 40960, "[");
    
    for (uint16_t i = 0; i < count; i++) {
        // Skip points with zero timestamp (uninitialized)
        if (data[i].timestamp == 0) continue;
        
        // Check buffer space
        if (pos > 40000) break;  // Safety limit
        
        pos += snprintf(json_buf + pos, 40960 - pos,
            "%s{\"timestamp\":%lu,\"indoor\":%.1f,\"heatsink\":%.1f,\"fan\":%u,\"peltier_on\":%s}",
            (pos > 1) ? "," : "",
            data[i].timestamp,
            data[i].temp_indoor,
            data[i].temp_heatsink,
            data[i].fan_duty,
            data[i].peltier_on ? "true" : "false");
    }
    
    snprintf(json_buf + pos, 40960 - pos, "]");
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, json_buf, strlen(json_buf));
    free(json_buf);
    return ESP_OK;
}

static esp_err_t handler_api_graph_save(httpd_req_t *req) {
    data_logger_save_to_nvs();
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\",\"msg\":\"Graph-Daten in NVS gespeichert\"}");
    return ESP_OK;
}

static esp_err_t handler_api_wifi_reset(httpd_req_t *req) {
    ESP_LOGW(TAG, "WiFi reset requested via web interface");
    wifi_reset_credentials();
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\",\"msg\":\"WiFi-Credentials gelöscht, AP-Modus gestartet\"}");
    return ESP_OK;
}

// ===== Energy Data Handler =====
static esp_err_t handler_api_energy(httpd_req_t *req) {
    ESP_LOGI(TAG, "Energy API called");
    
    // DSM-Daten herunterladen, falls verfügbar
    if (dsm_uploader_is_enabled()) {
        dsm_uploader_download();
    }
    
    uint16_t count = 0;
    const energy_session_t *sessions = energy_tracker_get_sessions(&count);
    
    ESP_LOGI(TAG, "Energy API: got %d local sessions", count);
    
    // DSM-Daten abrufen, falls verfügbar
    const cJSON *dsm_sessions = NULL;
    bool use_dsm_data = dsm_uploader_is_data_available();
    if (use_dsm_data) {
        dsm_sessions = dsm_uploader_get_sessions();
        ESP_LOGI(TAG, "Energy API: DSM data available");
    }
    
    // Build JSON array (10KB buffer)
    char *json_buf = malloc(10240);
    if (!json_buf) {
        ESP_LOGE(TAG, "Energy API: Out of memory");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_FAIL;
    }
    
    int pos = snprintf(json_buf, 10240, "{\"sessions\":[");
    
    bool first_session = true;
    
    // DSM-Daten zuerst (falls verfügbar und chronologisch sortiert)
    if (use_dsm_data && dsm_sessions) {
        cJSON *session = dsm_sessions->child;
        while (session) {
            if (!first_session) {
                pos += snprintf(json_buf + pos, 10240 - pos, ",");
            }
            
            pos += snprintf(json_buf + pos, 10240 - pos,
                "{\"timestamp\":%lu,\"datetime\":\"%s\",\"duration_min\":%d,\"duration_formatted\":\"%02lu:%02lu:00\",\"start_temp\":%.1f,\"end_temp\":%.1f,\"energy_wh\":%.2f,\"min_temp\":%.1f,\"max_temp\":%.1f,\"pwm_period\":%d,\"auto_duty_enabled\":%s,\"ad_cycle_measured\":%.1f,\"source\":\"dsm\"}",
                (uint32_t)cJSON_GetNumberValue(cJSON_GetObjectItem(session, "timestamp")),
                cJSON_GetStringValue(cJSON_GetObjectItem(session, "datetime")),
                (int)cJSON_GetNumberValue(cJSON_GetObjectItem(session, "duration_min")),
                (uint32_t)cJSON_GetNumberValue(cJSON_GetObjectItem(session, "duration_min")) / 60,
                (uint32_t)cJSON_GetNumberValue(cJSON_GetObjectItem(session, "duration_min")) % 60,
                cJSON_GetNumberValue(cJSON_GetObjectItem(session, "start_temp")),
                cJSON_GetNumberValue(cJSON_GetObjectItem(session, "end_temp")),
                cJSON_GetNumberValue(cJSON_GetObjectItem(session, "energy_wh")),
                cJSON_GetNumberValue(cJSON_GetObjectItem(session, "min_temp")),
                cJSON_GetNumberValue(cJSON_GetObjectItem(session, "max_temp")),
                (int)cJSON_GetNumberValue(cJSON_GetObjectItem(session, "pwm_period")),
                cJSON_IsTrue(cJSON_GetObjectItem(session, "auto_duty_enabled")) ? "true" : "false",
                cJSON_GetNumberValue(cJSON_GetObjectItem(session, "ad_cycle_measured")));
            
            first_session = false;
            session = session->next;
        }
    }
    
    // Lokale Sessions danach (nur wenn keine DSM-Daten verfügbar)
    if (!use_dsm_data) {
    // Sessions durchlaufen
    for (int i = 0; i < count; i++) {
        // Check buffer space
        if (pos > 10000) break;  // Safety limit
        
        // Formatiere Dauer aus Minuten
        uint32_t hours = sessions[i].duration_min / 60;
        uint32_t minutes = sessions[i].duration_min % 60;
        
        // Formatiere Datum aus Timestamp
        time_t timestamp = sessions[i].timestamp;
        struct tm timeinfo;
        localtime_r(&timestamp, &timeinfo);
        char datetime_str[32];
        strftime(datetime_str, sizeof(datetime_str), "%Y-%m-%d %H:%M:%S", &timeinfo);
        
        if (!first_session) {
            pos += snprintf(json_buf + pos, 10240 - pos, ",");
        }
        
        pos += snprintf(json_buf + pos, 10240 - pos,
            "{\"timestamp\":%lu,\"datetime\":\"%s\",\"duration_min\":%d,\"duration_formatted\":\"%02lu:%02lu:00\",\"start_temp\":%.1f,\"end_temp\":%.1f,\"energy_wh\":%.2f,\"min_temp\":%.1f,\"max_temp\":%.1f,\"pwm_period\":%d,\"auto_duty_enabled\":%s,\"ad_cycle_measured\":%.1f,\"source\":\"local\"}",
            sessions[i].timestamp,
            datetime_str,
            sessions[i].duration_min,
            hours, minutes,
            sessions[i].start_temp / 10.0f,
            sessions[i].end_temp / 10.0f,
            sessions[i].energy_wh / 100.0f,
            sessions[i].min_temp / 10.0f,
            sessions[i].max_temp / 10.0f,
            sessions[i].pwm_period,
            sessions[i].auto_duty_enabled ? "true" : "false",
            (float)sessions[i].auto_duty_cycle);
            
        first_session = false;
    }
    }

    snprintf(json_buf + pos, 10240 - pos, "]}");
    ESP_LOGI(TAG, "Energy API: sending JSON: %s", json_buf);
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, json_buf, strlen(json_buf));
    free(json_buf);
    return ESP_OK;
}

// ===== Energy Clear Handler =====
static esp_err_t handler_api_energy_clear(httpd_req_t *req) {
    ESP_LOGI(TAG, "Energy clear API called");
    
    energy_tracker_clear_nvs();
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\",\"msg\":\"Energy data cleared from NVS\"}");
    return ESP_OK;
}

// Catch-all handler for captive portal redirect
static esp_err_t handler_captive_redirect(httpd_req_t *req) {
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://10.1.1.1/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// ===== DNS Captive Portal =====

static void dns_task(void *pvParameters) {
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS socket creation failed");
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in server_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = INADDR_ANY,
    };
    bind(sock, (struct sockaddr *)&server_addr, sizeof(server_addr));

    uint8_t rx_buf[512];
    uint8_t tx_buf[512];

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int len = recvfrom(sock, rx_buf, sizeof(rx_buf), 0,
                          (struct sockaddr *)&client_addr, &addr_len);
        if (len < 12) continue;

        // Build minimal DNS response pointing to 10.1.1.1
        memcpy(tx_buf, rx_buf, len);
        tx_buf[2] = 0x81; tx_buf[3] = 0x80;  // Response flags
        tx_buf[6] = 0x00; tx_buf[7] = 0x01;  // 1 answer

        int offset = len;
        // Pointer to question name
        tx_buf[offset++] = 0xC0;
        tx_buf[offset++] = 0x0C;
        // Type A
        tx_buf[offset++] = 0x00; tx_buf[offset++] = 0x01;
        // Class IN
        tx_buf[offset++] = 0x00; tx_buf[offset++] = 0x01;
        // TTL 60s
        tx_buf[offset++] = 0x00; tx_buf[offset++] = 0x00;
        tx_buf[offset++] = 0x00; tx_buf[offset++] = 0x3C;
        // Data length 4
        tx_buf[offset++] = 0x00; tx_buf[offset++] = 0x04;
        // IP 10.1.1.1
        tx_buf[offset++] = 10;
        tx_buf[offset++] = 1;
        tx_buf[offset++] = 1;
        tx_buf[offset++] = 1;

        sendto(sock, tx_buf, offset, 0,
               (struct sockaddr *)&client_addr, addr_len);
    }

    close(sock);
    vTaskDelete(NULL);
}

// ===== Public API =====

void webserver_init(void) {
    ESP_LOGI(TAG, "=== webserver_init() START ===");
    
    // Log Handler registrieren
    ESP_LOGI(TAG, "Setting log handler...");
    esp_log_level_set("*", ESP_LOG_INFO);
    // esp_log_set_vprintf(log_handler);  // DEAKTIVIERT - blockiert!

    ESP_LOGI(TAG, "Creating HTTP server config...");
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 15;
    config.uri_match_fn = httpd_uri_match_wildcard;

    ESP_LOGI(TAG, "Starting HTTP server...");
    if (httpd_start(&s_server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server");
        return;
    }
    ESP_LOGI(TAG, "HTTP server started successfully");

    // Register URI handlers
    httpd_uri_t uri_index = {
        .uri = "/", .method = HTTP_GET, .handler = handler_index
    };
    httpd_uri_t uri_api_status = {
        .uri = "/api/status", .method = HTTP_GET, .handler = handler_api_status
    };
    httpd_uri_t uri_api_tasks = {
        .uri = "/api/tasks", .method = HTTP_GET, .handler = handler_api_tasks
    };
    httpd_uri_t uri_api_config = {
        .uri = "/api/config", .method = HTTP_POST, .handler = handler_api_config
    };
    httpd_uri_t uri_api_wifi = {
        .uri = "/api/wifi", .method = HTTP_POST, .handler = handler_api_wifi
    };
    httpd_uri_t uri_api_ota = {
        .uri = "/api/ota", .method = HTTP_POST, .handler = handler_api_ota
    };
    httpd_uri_t uri_api_ota_status = {
        .uri = "/api/ota/status", .method = HTTP_GET, .handler = handler_api_ota_status
    };
    httpd_uri_t uri_api_graph = {
        .uri = "/api/graph", .method = HTTP_GET, .handler = handler_api_graph
    };
    httpd_uri_t uri_api_graph_save = {
        .uri = "/api/graph/save", .method = HTTP_POST, .handler = handler_api_graph_save
    };
    httpd_uri_t uri_api_wifi_reset = {
        .uri = "/api/wifi/reset", .method = HTTP_POST, .handler = handler_api_wifi_reset
    };
    httpd_uri_t uri_api_energy = {
        .uri = "/api/energy", .method = HTTP_GET, .handler = handler_api_energy
    };
    httpd_uri_t uri_api_energy_clear = {
        .uri = "/api/energy/clear", .method = HTTP_POST, .handler = handler_api_energy_clear
    };
    httpd_uri_t uri_api_nvs_save = {
        .uri = "/api/nvs/save", .method = HTTP_POST, .handler = handler_api_nvs_save
    };
    httpd_uri_t uri_api_factory_reset = {
        .uri = "/api/factory_reset", .method = HTTP_POST, .handler = handler_api_factory_reset
    };
    httpd_uri_t uri_api_reset = {
        .uri = "/api/reset", .method = HTTP_POST, .handler = handler_api_reset
    };
    httpd_uri_t uri_api_logs = {
        .uri = "/api/logs", .method = HTTP_GET, .handler = handler_api_logs
    };
    // Catch-all for captive portal (must be last)
    httpd_uri_t uri_catchall = {
        .uri = "/*", .method = HTTP_GET, .handler = handler_captive_redirect
    };

    httpd_register_uri_handler(s_server, &uri_index);
    httpd_register_uri_handler(s_server, &uri_api_status);
    httpd_register_uri_handler(s_server, &uri_api_tasks);
    httpd_register_uri_handler(s_server, &uri_api_config);
    httpd_register_uri_handler(s_server, &uri_api_wifi);
    httpd_register_uri_handler(s_server, &uri_api_ota);
    httpd_register_uri_handler(s_server, &uri_api_ota_status);
    httpd_register_uri_handler(s_server, &uri_api_graph);
    httpd_register_uri_handler(s_server, &uri_api_graph_save);
    httpd_register_uri_handler(s_server, &uri_api_wifi_reset);
    httpd_register_uri_handler(s_server, &uri_api_energy);
    httpd_register_uri_handler(s_server, &uri_api_energy_clear);
    httpd_register_uri_handler(s_server, &uri_api_nvs_save);
    httpd_register_uri_handler(s_server, &uri_api_factory_reset);
    httpd_register_uri_handler(s_server, &uri_api_reset);
    httpd_register_uri_handler(s_server, &uri_api_logs);
    if (wifi_get_mode() == WIFI_MODE_AP) {
        httpd_register_uri_handler(s_server, &uri_catchall);
    }

    ESP_LOGI(TAG, "HTTP server started");

    // Start captive DNS if in AP mode
    if (wifi_get_mode() == WIFI_MODE_AP) {
        ESP_LOGI(TAG, "Starting captive DNS...");
        webserver_start_captive_dns();
    }
    
    ESP_LOGI(TAG, "=== webserver_init() COMPLETE ===");
}

void webserver_start_captive_dns(void) {
    if (s_dns_task == NULL) {
        xTaskCreate(dns_task, "dns_captive", 4096, NULL, 2, &s_dns_task);
        ESP_LOGI(TAG, "Captive DNS started");
    }
}

void webserver_stop_captive_dns(void) {
    if (s_dns_task != NULL) {
        vTaskDelete(s_dns_task);
        s_dns_task = NULL;
        ESP_LOGI(TAG, "Captive DNS stopped");
    }
}
