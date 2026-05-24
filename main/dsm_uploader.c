#include "dsm_uploader.h"
#include "energy_tracker.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "dsm_uploader";

static dsm_status_t s_status = DSM_STATUS_IDLE;
static TaskHandle_t s_upload_task = NULL;

// JSON-String für Sessions erstellen
static char* create_sessions_json(const energy_session_t* sessions, uint16_t count) {
    cJSON *root = cJSON_CreateArray();
    if (root == NULL) {
        ESP_LOGE(TAG, "Failed to create JSON array");
        return NULL;
    }

    for (uint16_t i = 0; i < count; i++) {
        cJSON *session = cJSON_CreateObject();
        if (session == NULL) {
            ESP_LOGE(TAG, "Failed to create JSON object");
            cJSON_Delete(root);
            return NULL;
        }

        // Session-Daten als JSON hinzufügen
        cJSON_AddNumberToObject(session, "timestamp", sessions[i].timestamp);
        cJSON_AddNumberToObject(session, "duration_min", sessions[i].duration_min);
        cJSON_AddNumberToObject(session, "start_temp", sessions[i].start_temp / 10.0f);
        cJSON_AddNumberToObject(session, "end_temp", sessions[i].end_temp / 10.0f);
        cJSON_AddNumberToObject(session, "energy_wh", sessions[i].energy_wh / 100.0f);
        cJSON_AddNumberToObject(session, "min_temp", sessions[i].min_temp / 10.0f);
        cJSON_AddNumberToObject(session, "max_temp", sessions[i].max_temp / 10.0f);
        cJSON_AddNumberToObject(session, "pwm_period", sessions[i].pwm_period);
        cJSON_AddNumberToObject(session, "auto_duty_cycle", sessions[i].auto_duty_cycle);
        cJSON_AddBoolToObject(session, "auto_duty_enabled", sessions[i].auto_duty_enabled);

        cJSON_AddItemToArray(root, session);
    }

    char *json_string = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    if (json_string == NULL) {
        ESP_LOGE(TAG, "Failed to print JSON");
        return NULL;
    }

    ESP_LOGI(TAG, "Created JSON with %u sessions (size: %zu bytes)", count, strlen(json_string));
    return json_string;
}

// HTTP POST Event Handler
static esp_err_t http_event_handler(esp_http_client_event_t *evt) {
    switch (evt->event_id) {
        case HTTP_EVENT_ON_DATA:
            ESP_LOGD(TAG, "HTTP_EVENT_ON_DATA, len=%d", evt->data_len);
            break;
        case HTTP_EVENT_ON_FINISH:
            ESP_LOGI(TAG, "HTTP_EVENT_ON_FINISH");
            break;
        case HTTP_EVENT_DISCONNECTED:
            ESP_LOGI(TAG, "HTTP_EVENT_DISCONNECTED");
            break;
        default:
            break;
    }
    return ESP_OK;
}

// HTTP POST zu DSM ausführen
static esp_err_t upload_to_dsm(const char* json_data) {
    char url[128];
    snprintf(url, sizeof(url), "http://%s:%d%s", DSM_HOST, DSM_PORT, DSM_UPLOAD_PATH);
    
    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = DSM_TIMEOUT_MS,
        .event_handler = http_event_handler,
        .keep_alive_enable = true,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG, "Failed to initialize HTTP client");
        return ESP_FAIL;
    }

    // Headers setzen
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "User-Agent", "ESP32-Cooler/1.0");

    // POST-Body setzen
    esp_http_client_set_post_field(client, json_data, strlen(json_data));

    // Request ausführen
    esp_err_t err = esp_http_client_perform(client);
    if (err == ESP_OK) {
        int status = esp_http_client_get_status_code(client);
        ESP_LOGI(TAG, "HTTP POST status = %d", status);
        if (status >= 200 && status < 300) {
            err = ESP_OK;
        } else {
            ESP_LOGE(TAG, "HTTP POST failed with status %d", status);
            err = ESP_FAIL;
        }
    } else {
        ESP_LOGE(TAG, "HTTP POST failed: %s", esp_err_to_name(err));
    }

    esp_http_client_cleanup(client);
    return err;
}

// Upload-Task (asynchron)
static void upload_task(void *pvParameters) {
    ESP_LOGI(TAG, "Upload task started");

    // Sessions abrufen
    uint16_t session_count = 0;
    const energy_session_t* sessions = energy_tracker_get_sessions(&session_count);
    
    if (session_count == 0) {
        ESP_LOGW(TAG, "No sessions to upload");
        s_status = DSM_STATUS_FAILED;
        s_upload_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    // JSON erstellen
    char* json_data = create_sessions_json(sessions, session_count);
    if (json_data == NULL) {
        ESP_LOGE(TAG, "Failed to create JSON");
        s_status = DSM_STATUS_FAILED;
        s_upload_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    // Retry-Loop
    s_status = DSM_STATUS_UPLOADING;
    for (int retry = 0; retry < DSM_MAX_RETRIES; retry++) {
        ESP_LOGI(TAG, "Upload attempt %d/%d", retry + 1, DSM_MAX_RETRIES);
        
        esp_err_t err = upload_to_dsm(json_data);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Upload successful");
            s_status = DSM_STATUS_SUCCESS;
            free(json_data);
            s_upload_task = NULL;
            vTaskDelete(NULL);
            return;
        }

        ESP_LOGW(TAG, "Upload failed, retry %d/%d", retry + 1, DSM_MAX_RETRIES);
        if (retry < DSM_MAX_RETRIES - 1) {
            vTaskDelay(pdMS_TO_TICKS(2000));  // 2 Sekunden warten vor Retry
        }
    }

    // Alle Retries fehlgeschlagen
    ESP_LOGE(TAG, "Upload failed after %d retries", DSM_MAX_RETRIES);
    s_status = DSM_STATUS_FAILED;
    free(json_data);
    s_upload_task = NULL;
    vTaskDelete(NULL);
}

void dsm_uploader_init(void) {
    ESP_LOGI(TAG, "DSM uploader initialized");
    s_status = DSM_STATUS_IDLE;
}

void dsm_upload_sessions_async(void) {
    // Prüfen ob bereits ein Upload läuft
    if (s_upload_task != NULL) {
        ESP_LOGW(TAG, "Upload already in progress, skipping");
        return;
    }

    // Task erstellen
    BaseType_t ret = xTaskCreate(upload_task, "dsm_upload", 4096, NULL, 3, &s_upload_task);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create upload task");
        s_status = DSM_STATUS_FAILED;
    } else {
        ESP_LOGI(TAG, "Upload task created");
    }
}

dsm_status_t dsm_get_status(void) {
    return s_status;
}

void dsm_upload_trigger(void) {
    ESP_LOGI(TAG, "Manual upload trigger");
    dsm_upload_sessions_async();
}
