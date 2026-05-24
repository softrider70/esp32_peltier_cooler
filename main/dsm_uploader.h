#pragma once

#include <stdint.h>
#include <stdbool.h>

// DSM-Konfiguration
#define DSM_HOST "192.168.1.10"
#define DSM_PORT 80
#define DSM_UPLOAD_PATH "/api/energy/upload"
#define DSM_DOWNLOAD_PATH "/api/energy/download"
#define DSM_TIMEOUT_MS 10000  // 10 Sekunden Timeout
#define DSM_MAX_RETRIES 3     // Maximale Wiederholungsversuche

// DSM-Uploader Status
typedef enum {
    DSM_STATUS_IDLE = 0,
    DSM_STATUS_UPLOADING,
    DSM_STATUS_SUCCESS,
    DSM_STATUS_FAILED
} dsm_status_t;

// DSM-Uploader initialisieren
void dsm_uploader_init(void);

// Energie-Sessions zu DSM hochladen (asynchron)
// Wird beim Peltier-Ausschalten aufgerufen
void dsm_upload_sessions_async(void);

// DSM-Uploader Status abfragen
dsm_status_t dsm_get_status(void);

// Manuelles Upload-Trigger (für Testing)
void dsm_upload_trigger(void);
