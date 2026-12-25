#include "guardian_state.h"
#include "ups_profile.h"
#include "esp_log.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include <ctime>

static SemaphoreHandle_t state_mutex;
static GuardianSnapshot state;
static GuardianOutage outage_history[10];
static size_t outage_count;
static GuardianCommunicationEvent communication_history[10];
static size_t communication_count;
static constexpr const char *OUTAGE_NAMESPACE = "guardian";
static constexpr int64_t DATA_STALE_AFTER_MS = 4000;

struct StoredOutages {
    uint32_t version;
    uint32_t count;
    GuardianOutage entries[10];
};

struct StoredCommunicationEvents {
    uint32_t version;
    uint32_t count;
    GuardianCommunicationEvent entries[10];
};

static bool is_outage(PowerCondition condition) {
    return condition == PowerCondition::OnBattery ||
           condition == PowerCondition::LowBattery;
}

static int64_t now_epoch() {
    const time_t now = time(nullptr);
    return now >= 1700000000 ? static_cast<int64_t>(now) : 0;
}

static bool snapshot_is_stale(const GuardianSnapshot &snapshot, int64_t now_ms) {
    return snapshot.data_valid && snapshot.last_update_ms > 0 &&
           now_ms - snapshot.last_update_ms >= DATA_STALE_AFTER_MS;
}

static void freshness_supervisor_task(void *) {
    while (true) {
        const int64_t now_ms = esp_timer_get_time() / 1000;
        bool expired = false;
        xSemaphoreTake(state_mutex, portMAX_DELAY);
        if (snapshot_is_stale(state, now_ms)) {
            state.data_valid = false;
            state.condition = PowerCondition::CommunicationLost;
            state.last_error_ms = now_ms;
            expired = true;
        }
        xSemaphoreGive(state_mutex);
        if (expired) {
            guardian_record_communication_event(
                CommunicationEventType::Lost, 2 /* USB_TRANSFER_STATUS_TIMED_OUT */);
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

static void persist_outages() {
    StoredOutages stored = {};
    stored.version = 1;
    stored.count = static_cast<uint32_t>(outage_count);
    for (size_t i = 0; i < outage_count; ++i) stored.entries[i] = outage_history[i];
    nvs_handle_t nvs;
    if (nvs_open(OUTAGE_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) return;
    if (nvs_set_blob(nvs, "outages", &stored, sizeof(stored)) == ESP_OK) nvs_commit(nvs);
    nvs_close(nvs);
}

static void persist_communication_events() {
    StoredCommunicationEvents stored = {};
    stored.version = 1;
    stored.count = static_cast<uint32_t>(communication_count);
    for (size_t i = 0; i < communication_count; ++i) stored.entries[i] = communication_history[i];
    nvs_handle_t nvs;
    if (nvs_open(OUTAGE_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) return;
    if (nvs_set_blob(nvs, "comm_events", &stored, sizeof(stored)) == ESP_OK) nvs_commit(nvs);
    nvs_close(nvs);
}

void guardian_state_init() {
    state_mutex = xSemaphoreCreateMutex();
    state = {
        .hid = false,
        .measurements = 0,
        .capabilities = 0,
        .product = {},
        .flags = 0,
        .extra = {},
        .condition = PowerCondition::Starting,
        .data_valid = false,
        .usb_vid = 0,
        .usb_pid = 0,
        .input_voltage = 0,
        .output_voltage = 0,
        .battery_voltage = 0,
        .frequency = 0,
        .load_percent = 0,
        .battery_percent = 0,
        .runtime_seconds = 0,
        .last_update_ms = 0,
        .monitoring_started_ms = 0,
        .last_error_ms = 0,
        .consecutive_failures = 0,
        .recovery_count = 0,
        .automatic_restarts = 0,
        .last_usb_status = 0,
        .nut = {},
    };
    outage_count = 0;
    communication_count = 0;
    StoredOutages stored = {};
    size_t stored_size = sizeof(stored);
    nvs_handle_t nvs;
    if (nvs_open(OUTAGE_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        NutIdentity id{};
        size_t len=sizeof(id);
        if (nvs_get_blob(nvs,"nut_id_v1",&id,&len)==ESP_OK && len==sizeof(id) &&
            *id.manufacturer && *id.model && !id.manufacturer[sizeof(id.manufacturer)-1] &&
            !id.model[sizeof(id.model)-1]) state.nut=id;
        if (nvs_get_blob(nvs, "outages", &stored, &stored_size) == ESP_OK &&
            stored.version == 1 && stored.count <= 10) {
            outage_count = stored.count;
            for (size_t i = 0; i < outage_count; ++i) outage_history[i] = stored.entries[i];
        }
        nvs_close(nvs);
    }
    stored_size = sizeof(StoredCommunicationEvents);
    StoredCommunicationEvents stored_events = {};
    if (nvs_open(OUTAGE_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        if (nvs_get_blob(nvs, "comm_events", &stored_events, &stored_size) == ESP_OK &&
            stored_events.version == 1 && stored_events.count <= 10) {
            communication_count = stored_events.count;
            for (size_t i = 0; i < communication_count; ++i) {
                communication_history[i] = stored_events.entries[i];
            }
        }
        nvs_close(nvs);
    }
    xTaskCreate(freshness_supervisor_task, "state_freshness", 3072, nullptr, 5, nullptr);
}

GuardianSnapshot guardian_state_get() {
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    GuardianSnapshot copy = state;
    xSemaphoreGive(state_mutex);
    // Segunda barrera: NUT, web y LED no aceptan una lectura antigua aunque la
    // tarea USB quedase bloqueada antes de actualizar el estado compartido.
    if (snapshot_is_stale(copy, esp_timer_get_time() / 1000)) {
        copy.data_valid = false;
        copy.condition = PowerCondition::CommunicationLost;
    }
    return copy;
}

void guardian_state_update(const GuardianSnapshot &snapshot) {
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    const bool was_outage = is_outage(state.condition);
    const bool is_now_outage = is_outage(snapshot.condition);
    const int64_t now = now_epoch();
    bool changed = false;
    if (!was_outage && is_now_outage) {
        if (outage_count > 0 && outage_history[outage_count - 1].ended_epoch == 0) {
            outage_history[outage_count - 1].condition = snapshot.condition;
        } else {
            if (outage_count == 10) {
                for (size_t i = 1; i < outage_count; ++i) outage_history[i - 1] = outage_history[i];
                --outage_count;
            }
            outage_history[outage_count++] = {
                .started_epoch = now,
                .ended_epoch = 0,
                .condition = snapshot.condition,
            };
        }
        changed = true;
    } else if (was_outage && is_now_outage && outage_count > 0) {
        if (outage_history[outage_count - 1].condition != snapshot.condition) {
            outage_history[outage_count - 1].condition = snapshot.condition;
            changed = true;
        }
    } else if (snapshot.condition == PowerCondition::Online && outage_count > 0 &&
               outage_history[outage_count - 1].ended_epoch == 0) {
        outage_history[outage_count - 1].ended_epoch = now;
        changed = true;
    }
    auto id=state.nut;
    const bool new_identity=ups::bind_identity(id,snapshot);
    state = snapshot;
    state.nut=id;
    xSemaphoreGive(state_mutex);
    if (new_identity) {
        nvs_handle_t nvs;
        esp_err_t err=nvs_open(OUTAGE_NAMESPACE,NVS_READWRITE,&nvs);
        if (err==ESP_OK) {
            err=nvs_set_blob(nvs,"nut_id_v1",&id,sizeof(id));
            if (err==ESP_OK) err=nvs_commit(nvs);
            nvs_close(nvs);
        }
        if (err!=ESP_OK) ESP_LOGE("guardian","Identidad NUT solo en RAM: %s",esp_err_to_name(err));
    }
    if (changed) persist_outages();
}

void guardian_record_communication_event(CommunicationEventType type, int detail) {
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    if (communication_count > 0) {
        const GuardianCommunicationEvent &last = communication_history[communication_count - 1];
        if (last.type == type && last.detail == detail) {
            xSemaphoreGive(state_mutex);
            return;
        }
    }
    if (communication_count == 10) {
        for (size_t i = 1; i < communication_count; ++i) {
            communication_history[i - 1] = communication_history[i];
        }
        --communication_count;
    }
    communication_history[communication_count++] = {
        .epoch = now_epoch(),
        .type = type,
        .detail = detail,
    };
    xSemaphoreGive(state_mutex);
    persist_communication_events();
}

size_t guardian_communication_history(GuardianCommunicationEvent *events, size_t capacity) {
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    size_t count = communication_count < capacity ? communication_count : capacity;
    for (size_t i = 0; i < count; ++i) events[i] = communication_history[i];
    xSemaphoreGive(state_mutex);
    return count;
}

void guardian_clear_communication_history() {
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    communication_count = 0;
    xSemaphoreGive(state_mutex);
    persist_communication_events();
}

size_t guardian_outage_history(GuardianOutage *outages, size_t capacity) {
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    size_t count = outage_count < capacity ? outage_count : capacity;
    for (size_t i = 0; i < count; ++i) outages[i] = outage_history[i];
    xSemaphoreGive(state_mutex);
    return count;
}

void guardian_clear_outage_history() {
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    outage_count = 0;
    xSemaphoreGive(state_mutex);
    persist_outages();
}

const char *guardian_nut_status(PowerCondition condition) {
    switch (condition) {
        case PowerCondition::Online: return "OL";
        case PowerCondition::OnBattery: return "OB DISCHRG";
        case PowerCondition::LowBattery: return "OB LB DISCHRG";
        case PowerCondition::Fault: return "ALARM";
        default: return "OFF";
    }
}

const char *guardian_condition_name(PowerCondition condition) {
    switch (condition) {
        case PowerCondition::Starting: return "iniciando";
        case PowerCondition::Online: return "en línea";
        case PowerCondition::OnBattery: return "funcionando con batería";
        case PowerCondition::LowBattery: return "batería baja";
        case PowerCondition::Fault: return "alarma";
        case PowerCondition::CommunicationLost: return "comunicación obsoleta";
        case PowerCondition::Recovering: return "recuperando comunicación";
        case PowerCondition::Disconnected: return "SAI desconectado";
    }
    return "desconocido";
}

const char *guardian_communication_event_name(CommunicationEventType type) {
    switch (type) {
        case CommunicationEventType::Lost: return "comunicación perdida";
        case CommunicationEventType::Restored: return "comunicación restablecida";
        case CommunicationEventType::Recovery: return "recuperación del endpoint USB";
        case CommunicationEventType::AutomaticRestart: return "reinicio automático del bus USB";
        case CommunicationEventType::Disconnected: return "dispositivo USB desconectado";
        case CommunicationEventType::HostRecovery: return "recuperación automática de USB Host";
    }
    return "evento desconocido";
}
