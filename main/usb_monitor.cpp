#include "usb_monitor.h"
#include "hid_recovery.h"
#include "usb_boot_policy.h"
#include "esp_ota_ops.h"

#include <cstdarg>
#include <atomic>
#include <mutex>
#include <cstdio>
#include <cstring>

#include "esp_attr.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "usb/usb_host.h"

#include "guardian_state.h"
#include "ups_profile.h"

static HidPower hid;

static const char *TAG = "usb_qx";
// Same running-task snapshot as ESP-IDF's TWDT report. Never touch NVS in an ISR.
RTC_NOINIT_ATTR static volatile uint32_t task_magic;
RTC_NOINIT_ATTR static volatile char running[2][16];
extern "C" void IRAM_ATTR esp_task_wdt_isr_user_handler(void) {
    task_magic=0;
    for (int cpu=0;cpu<2;cpu++) {
        const char *name=pcTaskGetName(xTaskGetCurrentTaskHandleForCore(cpu));
        int i=0;
        for (;name && i<15 && name[i];++i) running[cpu][i]=name[i];
        running[cpu][i]=0;
    }
    task_magic=0x54574413;
}
static constexpr uint16_t SUPPORTED_VID = 0x0665;
static constexpr uint16_t SUPPORTED_PID = 0x5161;
static constexpr uint8_t QX_INTERFACE = 0;
static constexpr uint8_t QX_INPUT_ENDPOINT = 0x81;
static constexpr const char *QX_PROBES[] = {"Q1\r", "QGS\r", "QS\r", "F\r", "I\r"};
static constexpr int64_t POLL_INTERVAL_MS = 1000;
static constexpr int64_t QUERY_TIMEOUT_MS = 2500;
static constexpr int64_t STALE_AFTER_MS = 4000;
// El puente Cypress puede tardar varios segundos en completar una transferencia
// pendiente. ESP-IDF solo permite cancelarla mediante halt/flush, operaciones
// potencialmente bloqueantes. Mantenemos la red y el supervisor disponibles y
// damos tiempo al callback antes de recurrir al reinicio completo.
static constexpr int64_t RECOVERY_TIMEOUT_MS = 15000;
static constexpr int64_t CLIENT_WATCHDOG_MS = 30000;
static constexpr int64_t RECOVERY_STABLE_RESET_MS = 300000;
static constexpr uint32_t MAX_CONSECUTIVE_OVERFLOWS = 3;
static constexpr uint32_t MAX_CONSECUTIVE_FAILURES = 6;
static constexpr uint32_t MAX_RECOVERY_RESTARTS = 3;

static char qx_status[128] = "esperando dispositivo USB";
static char last_qx_reply[128] = "";
// Only accessed from task context. Never mask interrupts for descriptor or trace copies.
static std::mutex diagnostics_mux;
static RawCycle pending_raw, published_raw;
static HidTrace trace;
static BootHid boot_hid{};
static std::atomic<bool> extra_requested{}, manual{};
static int64_t stage_base;
static std::atomic<bool> daemon_ready{}, client_ready{}, port_enabled{};
static std::atomic<unsigned> port_ms{}, new_devices{}, open_attempts{}, post_attempts{};
static std::atomic<int> open_error{}, device_count{}, port_error{};
struct OtaTarget { uint32_t partition; uint16_t vid,pid; uint32_t valid; };
static OtaTarget expected_ups{};
bool usb_save_ota_target(uint32_t partition,uint16_t vid,uint16_t pid,bool valid) {
    nvs_handle_t h;
    if (nvs_open("guardian",NVS_READWRITE,&h)!=ESP_OK) return false;
    OtaTarget t{partition,vid,pid,unsigned(valid)};
    bool ok=nvs_set_blob(h,"ota_usb",&t,sizeof(t))==ESP_OK && nvs_commit(h)==ESP_OK;
    nvs_close(h);
    return ok;
}
static void consume_target() {
    nvs_handle_t h;
    if (nvs_open("guardian",NVS_READWRITE,&h)!=ESP_OK) return;
    OtaTarget t{};
    size_t size=sizeof(t);
    if (nvs_get_blob(h,"ota_usb",&t,&size)==ESP_OK) {
        auto part=esp_ota_get_running_partition();
        if (nvs_erase_key(h,"ota_usb")==ESP_OK && nvs_commit(h)==ESP_OK &&
            size==sizeof(t) && part && t.partition==part->address && esp_reset_reason()==ESP_RST_SW)
            expected_ups=t;
    }
    nvs_close(h);
}
void usb_boot_copy(BootHid &out) {
    std::lock_guard<std::mutex> lock(diagnostics_mux);
    out=boot_hid;
}
void usb_request_extra() { extra_requested=true; }
void usb_copy_trace(HidTrace &out) {
    diagnostics_mux.lock();
    out=trace;
    diagnostics_mux.unlock();
}
// Read-only alternate measurements, last transfer cause and status mirrors.
static constexpr uint8_t extra_ids[]={34,35,38,54,122};
static size_t extra_index;

void usb_copy_raw(RawCycle &cycle) {
    diagnostics_mux.lock();
    cycle=published_raw;
    diagnostics_mux.unlock();
}
static uint8_t report_descriptor[4096];
static size_t report_size;

size_t usb_report_descriptor(unsigned char *out) {
    diagnostics_mux.lock();
    size_t n=report_size;
    memcpy(out,report_descriptor,n);
    diagnostics_mux.unlock();
    return n;
}
static portMUX_TYPE heartbeat_mux = portMUX_INITIALIZER_UNLOCKED;
static int64_t client_heartbeat_ms;
static bool client_started;
static std::atomic<bool> maintenance_mode{false};
enum class Pause { Idle, Requested, Stopping, Stopped, Cancel, Failed };
static std::atomic<Pause> ota_pause{Pause::Idle};
enum class HostCycle { Empty, Maintenance, HidLoss };
static HostCycle cycle_kind; // published to daemon through cycle_requested
static std::atomic<unsigned> auto_attempts{};
bool usb_ota_active() { return maintenance_mode.load() && !manual.load(); }
bool usb_manual_stopped() { return manual && ota_pause==Pause::Stopped; }
static int64_t recovery_stable_since_ms;
static constexpr uint32_t RECOVERY_RTC_MAGIC = 0x45504752;

struct RecoveryRtcState {
    uint32_t magic;
    uint32_t restart_streak;
    uint32_t restart_total;
};

// RTC_NOINIT conserva los contadores durante esp_restart(). RTC_DATA_ATTR se
// reinicializaba con la imagen y anulaba, en la práctica, el límite antibucle.
RTC_NOINIT_ATTR static RecoveryRtcState recovery_rtc;

// Breadcrumb only: the active USB operation need not be the watchdog culprit.
enum Phase : uint32_t { Idle, Events, Scan, Open, Close, Hid, Qx, Drain, ReleaseInterface,
                        FreeTransfers, CloseHandle, PublishGone, PhaseCount };
static constexpr uint32_t PHASE_MAGIC=0x45504800;
RTC_NOINIT_ATTR static volatile uint32_t rtc_phase;
// Keep the last bus transition separately: most of the idle time is spent
// inside handle_events, so the client phase alone cannot identify a hotplug.
enum BusEvent : uint32_t { NoEvent, Attached, Opened, Removed, Released, BusCount };
static constexpr uint32_t BUS_MAGIC=0x45504200;
RTC_NOINIT_ATTR static volatile uint32_t rtc_bus_event;
static const char *previous_bus="sin registro";
const char *usb_previous_bus_event() { return previous_bus; }
static const char *previous_phase="sin registro";
const char *usb_previous_wdt_phase() { return previous_phase; }

struct UsbClient {
    int64_t secondary_due, nominal_due;
    bool restart_host;
    bool lost_latched;
    int64_t drain_deadline;
    bool power_hid;
    int64_t input_retry_ms;
    int descriptor_length, mps, iface;
    usb_host_client_handle_t client;
    usb_device_handle_t device;
    usb_transfer_t *control;
    usb_transfer_t *input;
    uint8_t address;
    bool open_requested;
    bool close_requested;
    bool interface_claimed;
    bool control_in_flight;
    bool input_in_flight;
    bool control_event;
    bool input_event;
    bool query_active;
    bool recovery_pending;
    usb_transfer_status_t control_status;
    usb_transfer_status_t input_status;
    int input_size;
    char reply[128];
    size_t reply_size;
    int64_t next_query_ms;
    int64_t query_deadline_ms;
    int64_t recovery_deadline_ms;
    int64_t close_requested_ms;
    uint32_t overflow_streak;
    size_t probe_index;
};

static int64_t monotonic_ms() {
    return esp_timer_get_time() / 1000;
}

static void update_client_heartbeat(bool started = true) {
    portENTER_CRITICAL(&heartbeat_mux);
    client_heartbeat_ms = monotonic_ms();
    client_started = started;
    portEXIT_CRITICAL(&heartbeat_mux);
}

void usb_monitor_resume_after_ota() {
    auto old=ota_pause.exchange(Pause::Cancel);
    if (old==Pause::Requested || old==Pause::Failed || old==Pause::Idle)
        ota_pause=Pause::Idle;
    const auto now=monotonic_ms();
    portENTER_CRITICAL(&heartbeat_mux);
    maintenance_mode = false;
    client_heartbeat_ms = now;
    portEXIT_CRITICAL(&heartbeat_mux);
}

bool usb_monitor_pause_for_ota() {
    if (ota_pause!=Pause::Idle || maintenance_mode.exchange(true)) return false;
    ota_pause=Pause::Requested;
    const auto deadline=monotonic_ms()+12000;
    while (monotonic_ms()<deadline) {
        if (ota_pause==Pause::Stopped) return true;
        if (ota_pause==Pause::Failed) break;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    usb_monitor_resume_after_ota();
    return false;
}

// HTTP handlers are serialized. Use the same drain barrier as OTA.
bool usb_manual_control(bool start) {
    if (start) {
        if (!usb_manual_stopped()) return false;
        usb_monitor_resume_after_ota();
        manual=false;
        return true;
    }
    if (ota_pause!=Pause::Idle || maintenance_mode || monotonic_ms()<10000) return false;
    manual=true;
    if (usb_monitor_pause_for_ota()) return true;
    manual=false;
    return false;
}

static void set_status(const char *format, ...) {
    char text[sizeof(qx_status)] = {};
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    diagnostics_mux.lock();
    strlcpy(qx_status, text, sizeof(qx_status));
    diagnostics_mux.unlock();
}

static void set_reply(const char *reply) {
    diagnostics_mux.lock();
    strlcpy(last_qx_reply, reply ? reply : "", sizeof(last_qx_reply));
    diagnostics_mux.unlock();
}

void usb_monitor_copy_status(char *output, size_t output_size) {
    if (!output || output_size == 0) return;
    diagnostics_mux.lock();
    strlcpy(output, qx_status, output_size);
    diagnostics_mux.unlock();
}

void usb_monitor_copy_reply(char *output, size_t output_size) {
    if (!output || output_size == 0) return;
    diagnostics_mux.lock();
    strlcpy(output, last_qx_reply, output_size);
    diagnostics_mux.unlock();
}

static void client_event(const usb_host_client_event_msg_t *message, void *argument) {
    auto *context = static_cast<UsbClient *>(argument);
    if (message->event==USB_HOST_CLIENT_EVENT_NEW_DEV) ++new_devices;
    if (message->event == USB_HOST_CLIENT_EVENT_NEW_DEV && context->device == nullptr) {
        rtc_bus_event=BUS_MAGIC+Attached;
        context->address = message->new_dev.address;
        context->open_requested = true;
    } else if (message->event == USB_HOST_CLIENT_EVENT_DEV_GONE &&
               message->dev_gone.dev_hdl == context->device) {
        rtc_bus_event=BUS_MAGIC+Removed;
        context->close_requested = true;
        context->close_requested_ms = monotonic_ms();
    }
}

static void control_finished(usb_transfer_t *transfer) {
    auto *context = static_cast<UsbClient *>(transfer->context);
    context->control_status = transfer->status;
    context->control_in_flight = false;
    context->control_event = true;
}

static void input_finished(usb_transfer_t *transfer) {
    auto *context = static_cast<UsbClient *>(transfer->context);
    context->input_status = transfer->status;
    context->input_size = transfer->actual_num_bytes;
    context->input_in_flight = false;
    context->input_event = true;
}

static std::atomic<unsigned> host_cycles{}, client_stack{}, daemon_stack{}, daemon_tick{};
static std::atomic<int> cycle_error{};
static std::atomic<bool> cycle_requested{}, cycle_done{};

void usb_diagnostics(char *out, size_t size) {
    portENTER_CRITICAL(&heartbeat_mux);
    auto tick=client_heartbeat_ms;
    portEXIT_CRITICAL(&heartbeat_mux);
    const unsigned now=monotonic_ms();
    snprintf(out,size,",\"host_cycles\":%u,\"host_error\":%d,\"client_stack\":%u,\"daemon_stack\":%u,"
             "\"client_age_ms\":%u,\"daemon_age_ms\":%u,\"host_auto_attempts\":%u,"
             "\"usb_port\":%d,\"usb_client\":%d,\"usb_daemon\":%d,\"usb_devices\":%d,"
             "\"usb_new\":%u,\"usb_opens\":%u,\"usb_open_error\":%d,\"usb_port_error\":%d,"
             "\"usb_port_ms\":%u,\"post_ota_attempts\":%u,\"pre_ota_usb\":\"%04x:%04x\","
             "\"pre_ota_valid\":%u,\"ota_context\":%d",
             host_cycles.load(),cycle_error.load(),client_stack.load(),daemon_stack.load(),
             now-unsigned(tick),now-daemon_tick.load(),auto_attempts.load(),
             int(port_enabled.load()),int(client_ready.load()),int(daemon_ready.load()),device_count.load(),
             new_devices.load(),open_attempts.load(),open_error.load(),port_error.load(),
             port_ms.load(),post_attempts.load(),unsigned(expected_ups.vid),unsigned(expected_ups.pid),
             unsigned(expected_ups.valid),int(expected_ups.partition!=0));
}

static void daemon_task(void *) {
    bool freeing=false;
    while (true) {
        uint32_t flags=0;
        auto result=usb_host_lib_handle_events(pdMS_TO_TICKS(250), &flags);
        if (result!=ESP_OK && result!=ESP_ERR_TIMEOUT) vTaskDelay(pdMS_TO_TICKS(100));
        daemon_tick=unsigned(monotonic_ms());
        if (result==ESP_OK || result==ESP_ERR_TIMEOUT) daemon_ready=true;
        daemon_stack=uxTaskGetStackHighWaterMark(nullptr);
        if (!cycle_requested) continue;
        if (!freeing) {
            auto err=usb_host_device_free_all();
            if (err==ESP_ERR_NOT_FINISHED) { freeing=true; continue; }
            if (err!=ESP_OK) { cycle_error=err; cycle_requested=false; cycle_done=true; continue; }
        } else if (!(flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE)) continue;
        freeing=false;
        auto err=usb_host_uninstall();
        if (err==ESP_OK) {
            port_enabled=false;
            daemon_ready=false;
            device_count=0;
            if (cycle_kind==HostCycle::Maintenance) {
                Pause expected=Pause::Stopping;
                ota_pause.compare_exchange_strong(expected,Pause::Stopped);
                // No USB library call until cancellation. On success we reboot here.
                while (ota_pause==Pause::Stopped) vTaskDelay(pdMS_TO_TICKS(50));
            }
            vTaskDelay(pdMS_TO_TICKS(500));
            usb_host_config_t cfg{};
            cfg.root_port_unpowered=true;
            cfg.intr_flags=ESP_INTR_FLAG_LEVEL1;
            while ((err=usb_host_install(&cfg))!=ESP_OK) {
                cycle_error=err;
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
            ++host_cycles;
        }
        cycle_error=err;
        cycle_requested=false;
        cycle_done=true;
    }
}

static void publish_disconnected(bool record_event) {
    diagnostics_mux.lock();
    report_size=0;
    published_raw={};
    trace={};
    pending_raw.count=0;
    extra_index=0;
    diagnostics_mux.unlock();
    GuardianSnapshot snapshot = guardian_state_get();
    if (record_event && (snapshot.usb_vid != 0 || snapshot.data_valid)) {
        guardian_record_communication_event(CommunicationEventType::Disconnected);
    }
    snapshot.condition = PowerCondition::Disconnected;
    snapshot.data_valid = false;
    snapshot.usb_vid = 0;
    snapshot.hid=false;
    snapshot.product[0]=0;
    snapshot.capabilities=snapshot.measurements=snapshot.flags=0;
    snapshot.usb_pid = 0;
    snapshot.consecutive_failures = 0;
    snapshot.last_usb_status = USB_TRANSFER_STATUS_NO_DEVICE;
    snapshot.automatic_restarts = recovery_rtc.restart_total;
    guardian_state_update(snapshot);
    set_status("esperando dispositivo USB");
    set_reply("");
}

static int estimate_battery(float voltage) {
    float percentage = (voltage - 10.5f) * 100.0f / 3.1f;
    if (percentage < 0) percentage = 0;
    if (percentage > 100) percentage = 100;
    return static_cast<int>(percentage + 0.5f);
}

static int estimate_runtime(int battery_percent, int load_percent) {
    int effective_load = load_percent < 10 ? 10 : load_percent;
    float full_runtime_minutes = 20.0f * 10.0f / effective_load;
    if (full_runtime_minutes > 20.0f) full_runtime_minutes = 20.0f;
    return static_cast<int>(full_runtime_minutes * 60.0f * battery_percent / 100.0f);
}

static bool parse_qx_reply(const char *reply) {
    float input = 0, input_fault = 0, output = 0, frequency = 0, battery = 0;
    int load = 0;
    char temperature[8] = {};
    char flags[9] = {};
    int fields = sscanf(reply, "(%f %f %f %d %f %f %7s %8s",
                        &input, &input_fault, &output, &load, &frequency,
                        &battery, temperature, flags);
    if (fields < 8 || strlen(flags) < 8 || input < 0 || input > 300 ||
        output < 0 || output > 300 || load < 0 || load > 200 ||
        frequency < 0 || frequency > 100 || battery < 0 || battery > 100) {
        ESP_LOGW(TAG, "Respuesta Qx no reconocida: %s", reply);
        return false;
    }

    GuardianSnapshot snapshot = guardian_state_get();
    const bool communication_was_lost = !snapshot.data_valid && snapshot.last_update_ms > 0;
    const int64_t now = monotonic_ms();
    snapshot.data_valid = true;
    snapshot.input_voltage = input;
    snapshot.measurements=127;
    snapshot.output_voltage = output;
    snapshot.load_percent = load;
    snapshot.frequency = frequency;
    snapshot.battery_voltage = battery;
    snapshot.battery_percent = estimate_battery(battery);
    snapshot.runtime_seconds = estimate_runtime(snapshot.battery_percent, load);
    snapshot.last_update_ms = now;
    if (snapshot.monitoring_started_ms == 0) snapshot.monitoring_started_ms = now;
    snapshot.consecutive_failures = 0;
    snapshot.last_usb_status = USB_TRANSFER_STATUS_COMPLETED;
    snapshot.automatic_restarts = recovery_rtc.restart_total;
    if (flags[3] == '1') {
        snapshot.condition = PowerCondition::Fault;
    } else if (flags[1] == '1') {
        snapshot.condition = PowerCondition::LowBattery;
    } else if (flags[0] == '1') {
        snapshot.condition = PowerCondition::OnBattery;
    } else {
        snapshot.condition = PowerCondition::Online;
    }
    guardian_state_update(snapshot);
    if (communication_was_lost) {
        guardian_record_communication_event(CommunicationEventType::Restored);
    }
    if (recovery_stable_since_ms == 0) {
        recovery_stable_since_ms = now;
    } else if (now - recovery_stable_since_ms >= RECOVERY_STABLE_RESET_MS) {
        recovery_rtc.restart_streak = 0;
    }
    set_status("comunicación Qx estable");
    return true;
}

static bool allocate_transfers(UsbClient &context) {
    if (usb_host_transfer_alloc(sizeof(usb_setup_packet_t) + 8, 0, &context.control) != ESP_OK) {
        set_status("no se pudo reservar la transferencia de control");
        return false;
    }
    if (usb_host_transfer_alloc(8, 0, &context.input) != ESP_OK) {
        usb_host_transfer_free(context.control);
        context.control = nullptr;
        set_status("no se pudo reservar la transferencia de entrada");
        return false;
    }
    context.control->device_handle = context.device;
    context.control->callback = control_finished;
    context.control->context = &context;
    context.input->device_handle = context.device;
    context.input->bEndpointAddress = QX_INPUT_ENDPOINT;
    context.input->callback = input_finished;
    context.input->context = &context;
    context.input->num_bytes = 8;
    return true;
}

static bool submit_input(UsbClient &context) {
    context.input->num_bytes = 8;
    esp_err_t result = usb_host_transfer_submit(context.input);
    if (result == ESP_OK) context.input_in_flight = true;
    return result == ESP_OK;
}

static bool submit_command(UsbClient &context) {
    auto *setup = reinterpret_cast<usb_setup_packet_t *>(context.control->data_buffer);
    setup->bmRequestType = USB_BM_REQUEST_TYPE_DIR_OUT |
                           USB_BM_REQUEST_TYPE_TYPE_CLASS |
                           USB_BM_REQUEST_TYPE_RECIP_INTERFACE;
    setup->bRequest = 0x09;
    setup->wValue = 0x0200;
    setup->wIndex = QX_INTERFACE;
    setup->wLength = 8;
    uint8_t *payload = context.control->data_buffer + sizeof(usb_setup_packet_t);
    memset(payload, 0, 8);
    const char *command = QX_PROBES[context.probe_index];
    memcpy(payload, command, strlen(command));
    context.control->num_bytes = sizeof(usb_setup_packet_t) + 8;
    esp_err_t result = usb_host_transfer_submit_control(context.client, context.control);
    if (result == ESP_OK) context.control_in_flight = true;
    return result == ESP_OK;
}

static bool begin_query(UsbClient &context, int64_t now_ms) {
    if (context.control_in_flight || context.input_in_flight || context.recovery_pending) return false;
    context.reply_size = 0;
    memset(context.reply, 0, sizeof(context.reply));
    context.query_active = true;
    context.query_deadline_ms = now_ms + QUERY_TIMEOUT_MS;
    context.next_query_ms = 0;
    // El subcontrolador Cypress de NUT escribe primero el SET_REPORT y solo
    // después arma EP81. Armar EP81 antes podía recoger el informe saliente
    // ("Q1\r") como si fuese una respuesta y dejar la lectura real bloqueada.
    if (!submit_command(context)) {
        context.query_active = false;
        return false;
    }
    return true;
}

static void start_endpoint_recovery(UsbClient &context, usb_transfer_status_t status,
                                    int64_t now_ms) {
    GuardianSnapshot snapshot = guardian_state_get();
    snapshot.recovery_count++;
    snapshot.last_usb_status = status;
    snapshot.last_error_ms = now_ms;
    if (!snapshot.data_valid || snapshot.consecutive_failures >= 3) {
        snapshot.condition = PowerCondition::Recovering;
        snapshot.data_valid = false;
    }
    guardian_state_update(snapshot);
    guardian_record_communication_event(CommunicationEventType::Recovery, status);

    context.query_active = false;
    context.next_query_ms = 0;
    context.recovery_pending = true;
    context.recovery_deadline_ms = now_ms + RECOVERY_TIMEOUT_MS;
    // halt/flush/clear pueden bloquear según ESP-IDF. Esperamos brevemente el
    // callback pendiente y, si no llega, hacemos un reinicio controlado. Así la
    // monitorización nunca queda congelada dentro de esas llamadas síncronas.
    ESP_LOGW(TAG, "Recuperación EP81 no bloqueante (estado=%d)", status);
}

static bool automatic_usb_restart(usb_transfer_status_t status) {
    GuardianSnapshot snapshot = guardian_state_get();
    snapshot.condition = PowerCondition::Recovering;
    snapshot.data_valid = false;
    snapshot.last_usb_status = status;
    snapshot.last_error_ms = monotonic_ms();
    if (recovery_rtc.restart_streak >= MAX_RECOVERY_RESTARTS) {
        snapshot.condition = PowerCondition::CommunicationLost;
        guardian_state_update(snapshot);
        set_status("recuperación automática agotada; requiere reinicio manual");
        ESP_LOGE(TAG, "Se alcanzó el límite de reinicios USB automáticos");
        return false;
    }
    recovery_rtc.restart_streak++;
    recovery_rtc.restart_total++;
    snapshot.automatic_restarts = recovery_rtc.restart_total;
    guardian_state_update(snapshot);
    guardian_record_communication_event(CommunicationEventType::AutomaticRestart, status);
    set_status("reiniciando el bus USB tras errores persistentes");
    ESP_LOGE(TAG, "Reinicio controlado %lu/%lu por error USB %d",
             static_cast<unsigned long>(recovery_rtc.restart_streak),
             static_cast<unsigned long>(MAX_RECOVERY_RESTARTS), status);
    vTaskDelay(pdMS_TO_TICKS(750));
    esp_restart();
    return true;
}

static void client_watchdog_task(void *) {
    while (true) {
        int64_t heartbeat = 0;
        bool started = false;
        bool maintenance = false;
        portENTER_CRITICAL(&heartbeat_mux);
        heartbeat = client_heartbeat_ms;
        started = client_started;
        maintenance = maintenance_mode;
        portEXIT_CRITICAL(&heartbeat_mux);
        const int64_t now_ms = monotonic_ms();
        if (!maintenance && started && heartbeat > 0 &&
            now_ms - heartbeat >= CLIENT_WATCHDOG_MS) {
            set_status("tarea USB bloqueada; reinicio de seguridad");
            ESP_LOGE(TAG, "Watchdog USB: sin actividad durante %lld ms",
                     static_cast<long long>(now_ms - heartbeat));
            if (!automatic_usb_restart(USB_TRANSFER_STATUS_TIMED_OUT)) {
                vTaskDelete(nullptr);
                return;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void handle_failure(UsbClient &context, usb_transfer_status_t status,
                           int64_t now_ms, const char *reason) {
    recovery_stable_since_ms = 0;
    GuardianSnapshot snapshot = guardian_state_get();
    const bool was_valid = snapshot.data_valid;
    snapshot.consecutive_failures++;
    snapshot.last_usb_status = status;
    snapshot.last_error_ms = now_ms;
    snapshot.automatic_restarts = recovery_rtc.restart_total;
    if (status == USB_TRANSFER_STATUS_OVERFLOW) {
        context.overflow_streak++;
    } else {
        context.overflow_streak = 0;
    }
    if (snapshot.consecutive_failures >= 3 ||
        (snapshot.last_update_ms > 0 && now_ms - snapshot.last_update_ms >= STALE_AFTER_MS)) {
        snapshot.data_valid = false;
        snapshot.condition = PowerCondition::CommunicationLost;
    }
    guardian_state_update(snapshot);
    if (was_valid && !snapshot.data_valid) {
        guardian_record_communication_event(CommunicationEventType::Lost, status);
    }
    set_status("%s; fallo %lu", reason,
               static_cast<unsigned long>(snapshot.consecutive_failures));
    ESP_LOGW(TAG, "%s (estado=%d, consecutivos=%lu, overflow=%lu)", reason, status,
             static_cast<unsigned long>(snapshot.consecutive_failures),
             static_cast<unsigned long>(context.overflow_streak));

    if (context.overflow_streak >= MAX_CONSECUTIVE_OVERFLOWS ||
        snapshot.consecutive_failures >= MAX_CONSECUTIVE_FAILURES) {
        if (!automatic_usb_restart(status)) {
            context.overflow_streak = 0;
            start_endpoint_recovery(context, status, now_ms);
            context.recovery_deadline_ms = now_ms + 10000;
        }
        return;
    }
    start_endpoint_recovery(context, status, now_ms);
}

static bool append_input(UsbClient &context) {
    if (context.input_size <= 0) return false;
    size_t available = sizeof(context.reply) - context.reply_size - 1;
    size_t amount = static_cast<size_t>(context.input_size);
    if (amount > available) return false;
    memcpy(context.reply + context.reply_size, context.input->data_buffer, amount);
    context.reply_size += amount;
    context.reply[context.reply_size] = '\0';
    return true;
}

enum class ReplyResult {
    Incomplete,
    Valid,
    CypressEcho,
};

static ReplyResult process_reply(UsbClient &context) {
    char *frame = strchr(context.reply, '(');
    if (frame) {
        char *end = strchr(frame, '\r');
        if (end) {
            end[1] = '\0';
            set_reply(frame);
            return parse_qx_reply(frame) ? ReplyResult::Valid : ReplyResult::Incomplete;
        }
    }
    if (strchr(context.reply, '\r')) {
        // En 0665:5161 el primer informe de entrada puede ser el eco HID del
        // SET_REPORT. La respuesta serie aparece al cebar una nueva consulta;
        // dejar una lectura EP81 pendiente aquí termina siempre en timeout.
        set_reply(context.reply);
        context.reply_size = 0;
        memset(context.reply, 0, sizeof(context.reply));
        return ReplyResult::CypressEcho;
    }
    return ReplyResult::Incomplete;
}

static void mark_stale_if_needed(int64_t now_ms) {
    GuardianSnapshot snapshot = guardian_state_get();
    if (!snapshot.data_valid || snapshot.last_update_ms <= 0 ||
        now_ms - snapshot.last_update_ms < STALE_AFTER_MS) return;
    snapshot.data_valid = false;
    snapshot.condition = PowerCondition::CommunicationLost;
    snapshot.last_error_ms = now_ms;
    guardian_state_update(snapshot);
    guardian_record_communication_event(CommunicationEventType::Lost,
                                         USB_TRANSFER_STATUS_TIMED_OUT);
    set_status("datos Qx obsoletos; iniciando recuperación");
}

static bool release_device(UsbClient &context, bool temporary=false) {
    if (context.input_in_flight || context.control_in_flight) return false;
    if (context.interface_claimed) {
        rtc_phase=PHASE_MAGIC+ReleaseInterface;
        if (usb_host_interface_release(context.client, context.device, context.iface)!=ESP_OK)
            return false;
        context.interface_claimed=false;
    }
    rtc_phase=PHASE_MAGIC+FreeTransfers;
    if (context.control) {
        usb_host_transfer_free(context.control);
        context.control = nullptr;
    }
    if (context.input) {
        usb_host_transfer_free(context.input);
        context.input = nullptr;
    }
    if (context.device) {
        rtc_phase=PHASE_MAGIC+CloseHandle;
        if (usb_host_device_close(context.client, context.device)!=ESP_OK) return false;
        context.device = nullptr;
    }
    if (!temporary) {
        context.address = 0;
        context.lost_latched=false;
    }
    context.restart_host=false;
    context.power_hid=false;
    context.control_event=false;
    context.input_event=false;
    context.next_query_ms=0;
    context.iface=0;
    context.query_active = false;
    context.recovery_pending = false;
    context.close_requested = false;
    context.control_in_flight = false;
    context.input_in_flight = false;
    rtc_phase=PHASE_MAGIC+PublishGone;
    if (!temporary) {
        rtc_bus_event=BUS_MAGIC+Released;
        publish_disconnected(true);
    }
    else {
        pending_raw.count=0;
        extra_index=0;
        diagnostics_mux.lock();
        trace.armed=false;
        diagnostics_mux.unlock();
    }
    return true;
}

static void open_interrupt(UsbClient &c,const uint8_t *p,int total,int start) {
    for (int i=start;i+2<=total;i+=p[i]) {
        if (p[i]<2 || i+p[i]>total || p[i+1]==4) break;
        if (p[i+1]!=5 || p[i]<7 || !(p[i+2]&0x80) || (p[i+3]&3)!=3) continue;
        int size=p[i+4]+256*p[i+5];
        if (!size || size>64 || usb_host_transfer_alloc(size,0,&c.input)!=ESP_OK) return;
        c.input->device_handle=c.device;
        c.input->bEndpointAddress=p[i+2];
        c.input->num_bytes=size;
        c.input->callback=input_finished;
        c.input->context=&c;
        c.input_retry_ms=0;
        diagnostics_mux.lock();
        trace.endpoint=p[i+2];
        diagnostics_mux.unlock();
        return;
    }
}

static void listen_interrupt(UsbClient &c,int64_t now) {
    if (!c.input || c.input_in_flight || now<c.input_retry_ms) return;
    if (c.input_event) {
        c.input_event=false;
        bool valid=c.input_status==USB_TRANSFER_STATUS_COMPLETED &&
                   c.input_size>0 && c.input_size<=c.input->num_bytes;
        diagnostics_mux.lock();
        trace.armed=false;
        if (valid) {
            auto &event=trace.events[trace.inputs++ % 12];
            event.ms=now;
            event.size=c.input_size;
            memcpy(event.data,c.input->data_buffer,event.size);
            if (boot_hid.count<64) {
                auto &e=boot_hid.packets[boot_hid.count++];
                e.ms=now;
                e.size=event.size>8 ? 8 : event.size;
                memcpy(e.data,event.data,e.size);
            }
            if (event.size>=2 && event.data[0]==19 && event.data[1] && !boot_hid.ac) boot_hid.ac=now;
            if (event.size>=3 && event.data[0]==6 && event.data[2] && !boot_hid.discharge) boot_hid.discharge=now;
        } else ++trace.errors;
        diagnostics_mux.unlock();
        if (!valid) { c.input_retry_ms=now+1000; return; }
    }
    bool armed=usb_host_transfer_submit(c.input)==ESP_OK;
    c.input_in_flight=armed;
    diagnostics_mux.lock();
    trace.armed=armed;
    if (armed && !boot_hid.interrupt) boot_hid.interrupt=now;
    if (!armed) ++trace.errors;
    diagnostics_mux.unlock();
    if (!armed) c.input_retry_ms=now+1000;
}

static bool open_hid(UsbClient &c, int mps) {
    const usb_config_desc_t *config=nullptr;
    if (!mps || usb_host_get_active_config_descriptor(c.device,&config)!=ESP_OK) return false;
    auto p=reinterpret_cast<const uint8_t *>(config);
    int iface=-1;
    for (int i=0;i+2<=config->wTotalLength;) {
        int len=p[i];
        if (len<2 || i+len>config->wTotalLength) return false;
        if (p[i+1]==4 && len>=9) iface=p[i+5]==3 && !p[i+3] ? p[i+2] : -1;
        if (iface>=0 && p[i+1]==0x21 && len>=9 && p[i+6]==0x22) {
            int size=p[i+7]+256*p[i+8];
            if (!size || size>4096 || usb_host_interface_claim(c.client,c.device,iface,0)!=ESP_OK) return false;
            c.iface=iface;
            c.interface_claimed=true;
            c.power_hid=true;
            c.mps=mps;
            c.descriptor_length=size;
            if (usb_host_transfer_alloc(4104,0,&c.control)!=ESP_OK) return false;
            c.control->device_handle=c.device;
            c.control->callback=control_finished;
            c.control->context=&c;
            open_interrupt(c,p,config->wTotalLength,i+len);
            c.next_query_ms=monotonic_ms()+250;
            c.secondary_due=c.nominal_due=0;
            std::lock_guard<std::mutex> lock(diagnostics_mux);
            if (!boot_hid.opened) boot_hid.opened=monotonic_ms();
            return true;
        }
        i+=len;
    }
    return false;
}

static void poll_hid(UsbClient &c,int64_t now) {
    if (!c.control || c.close_requested) return;
    auto t=c.control;
    if (c.control_in_flight) {
        if (now>c.recovery_deadline_ms && !maintenance_mode) {
            automatic_usb_restart(USB_TRANSFER_STATUS_TIMED_OUT);
            c.recovery_deadline_ms=now+30000;
        }
        return;
    }
    if (c.control_event) {
        c.control_event=false;
        int n=t->actual_num_bytes-8;
        auto data=t->data_buffer+8;
        bool ok=c.control_status==USB_TRANSFER_STATUS_COMPLETED && n>=0 &&
                n<=int(t->data_buffer_size)-8;
        if (c.descriptor_length) {
            if (ok && n==c.descriptor_length) {
                diagnostics_mux.lock();
                memcpy(report_descriptor,data,n);
                report_size=n;
                diagnostics_mux.unlock();
            }
            if (!ok || n!=c.descriptor_length || !hid.parse(data,n)) {
                set_status("HID descriptor %d/%d estado %d AC %u descarga %u",n,c.descriptor_length,
                           c.control_status,hid.fields[HidPower::Ac].id,hid.fields[HidPower::Discharge].id);
                c.next_query_ms=now+3000;
                return;
            }
            c.descriptor_length=0;
        } else {
            auto req=reinterpret_cast<const usb_setup_packet_t *>(t->data_buffer);
            if (pending_raw.count<36) {
                auto &r=pending_raw.reports[pending_raw.count++];
                r.id=req->wValue & 255;
                r.type=req->wValue>>8;
                r.status=c.control_status;
                r.size=ok && n>0 ? (n>8 ? 8 : n) : 0;
                memcpy(r.bytes,data,r.size);
            }
            if (hid.cursor<HidPower::Count) {
                if (ok && n>0) hid.read(data,n);
                ++hid.cursor;
            } else ++extra_index;
        }
        bool more=hid.next();
        if (!more && extra_index==0 && !extra_requested.exchange(false)) extra_index=sizeof(extra_ids);
        if (!more) {
            while (extra_index<sizeof(extra_ids) && !hid.lengths[1][extra_ids[extra_index]]) ++extra_index;
        }
        if (!more && extra_index==sizeof(extra_ids)) {
            pending_raw.ms=now;
            diagnostics_mux.lock();
            // Compare matching reports, not varying poll sets or padding.
            if (!published_raw.count) trace.changed_ms=now;
            for (unsigned j=0;j<pending_raw.count;j++) {
                const auto &r=pending_raw.reports[j];
                for (unsigned k=0;k<published_raw.count;k++) {
                    const auto &old=published_raw.reports[k];
                    if (old.id==r.id && old.type==r.type &&
                        (old.status!=r.status || old.size!=r.size || memcmp(old.bytes,r.bytes,r.size)))
                        trace.changed_ms=now;
                }
                if (r.type!=3) continue;
                if (r.status || !r.size || r.bytes[0]!=r.id) ++trace.feature_errors;
                else ++trace.features;
            }
            published_raw=pending_raw;
            diagnostics_mux.unlock();
            pending_raw.count=0;
            extra_index=0;
            auto s=guardian_state_get();
            bool was_valid=s.data_valid;
            const bool sampled=now<=c.query_deadline_ms && hid.sample(s);
            const bool has_lost=sampled && (s.flags & (1u<<HidPower::Lost));
            const bool blocked=has_lost ? ups::communication_lost(s) : c.lost_latched;
            if (blocked) {
                if (!c.lost_latched) guardian_record_communication_event(CommunicationEventType::Lost);
                c.lost_latched=true;
                s.flags=1u<<HidPower::Lost;
                s.extra[HidPower::Lost-HidPower::Charging]=1;
                s.data_valid=false;
                s.measurements=0;
                s.condition=PowerCondition::CommunicationLost;
                s.last_error_ms=now;
                s.consecutive_failures++;
                recovery_stable_since_ms=0;
                set_status("APC: CommunicationLost, datos no fiables");
            } else if (sampled) {
                if (c.lost_latched || (!s.data_valid && s.last_update_ms)) guardian_record_communication_event(CommunicationEventType::Restored);
                c.lost_latched=false;
                s.data_valid=true;
                s.last_update_ms=now;
                if (!s.monitoring_started_ms) s.monitoring_started_ms=now;
                s.consecutive_failures=0;
                s.last_usb_status=0;
                if (!recovery_stable_since_ms) recovery_stable_since_ms=now;
                if (now-recovery_stable_since_ms>=RECOVERY_STABLE_RESET_MS) recovery_rtc.restart_streak=0;
                set_status("USB HID Power Device · comunicación activa");
            } else {
                recovery_stable_since_ms=0;
                if (was_valid) guardian_record_communication_event(CommunicationEventType::Lost, c.control_status);
                s.data_valid=false;
                s.condition=PowerCondition::CommunicationLost;
                s.consecutive_failures++;
                s.last_error_ms=now;
                s.last_usb_status=c.control_status;
                set_status("HID sin estado de red, campos %x",hid.seen);
            }
            guardian_state_update(s);
            char msg[128];
            snprintf(msg,sizeof(msg),"HID %x AC=%d DIS=%d LB=%d V=%d/%d/%d",hid.seen,
                     hid.values[7],hid.values[8],hid.values[9],hid.values[0],hid.values[1],hid.values[2]);
            set_reply(msg);
            hid.cursor=0;
            c.next_query_ms=now+(blocked ? 3000 : POLL_INTERVAL_MS);
            // Keep the 4 s freshness barrier intact during the staged start.
            if (now<stage_base+25000 && !blocked)
                c.next_query_ms=now<stage_base+22500 ? stage_base+22500 : stage_base+25000;
        }
    }
    if (now<c.next_query_ms) return;
    if (c.descriptor_length || hid.cursor==0) {
        c.query_deadline_ms=now+QUERY_TIMEOUT_MS;
        if (!c.descriptor_length) {
            hid.start_cycle(now>=c.secondary_due,now>=c.nominal_due);
            if (now>=c.secondary_due) c.secondary_due=now+10000;
            if (now>=c.nominal_due) c.nominal_due=now+300000;
        }
    }
    auto setup=reinterpret_cast<usb_setup_packet_t *>(t->data_buffer);
    bool desc=c.descriptor_length!=0;
    bool extra=!desc && !hid.next();
    if (extra && extra_index>=sizeof(extra_ids)) return;
    auto f=extra ? HidPower::Field{} : hid.fields[hid.cursor];
    if (extra) {
        f.id=extra_ids[extra_index];
        f.type=3;
    }
    setup->bmRequestType=desc ? 0x81 : 0xa1;
    setup->bRequest=desc ? 6 : 1;
    setup->wValue=desc ? 0x2200 : (f.type<<8)|f.id;
    setup->wIndex=c.iface;
    setup->wLength=desc ? c.descriptor_length : extra ? 1+(hid.lengths[1][f.id]+7)/8 : hid.bytes();
    const int bytes=8+((setup->wLength+c.mps-1)/c.mps)*c.mps;
    if (!setup->wLength || bytes>int(t->data_buffer_size)) {
        set_status("HID: tamaño de informe no válido");
        c.next_query_ms=now+3000;
        return;
    }
    t->num_bytes=bytes;
    if (usb_host_transfer_submit_control(c.client,t)==ESP_OK) {
        std::lock_guard<std::mutex> lock(diagnostics_mux);
        if (desc && !boot_hid.descriptor) boot_hid.descriptor=now;
        if (!desc && !boot_hid.first_query) boot_hid.first_query=now;
        if (!desc && now>=stage_base+25000 && !boot_hid.normal) boot_hid.normal=now;
        c.control_in_flight=true;
        c.recovery_deadline_ms=now+RECOVERY_TIMEOUT_MS;
    } else {
        set_status("HID: error al solicitar informe");
        c.next_query_ms=now+1000;
    }
}

static void open_device(UsbClient &context, int64_t now_ms) {
    context.open_requested = false;
    ++open_attempts;
    open_error=usb_host_device_open(context.client, context.address, &context.device);
    if (open_error!=ESP_OK) {
        set_status("no se pudo abrir el dispositivo USB");
        return;
    }
    const usb_device_desc_t *descriptor = nullptr;
    rtc_bus_event=BUS_MAGIC+Opened;
    if (usb_host_get_device_descriptor(context.device, &descriptor) != ESP_OK) {
        set_status("no se pudo leer el descriptor USB");
        usb_host_device_close(context.client, context.device);
        context.device = nullptr;
        return;
    }
    GuardianSnapshot snapshot = guardian_state_get();
    snapshot.usb_vid = descriptor->idVendor;
    snapshot.usb_pid = descriptor->idProduct;
    snapshot.hid=snapshot.usb_vid==0x051d && snapshot.usb_pid==2;
    if (!snapshot.hid) context.lost_latched=false;
    if (!context.lost_latched) snapshot.flags=0;
    snapshot.capabilities=snapshot.usb_vid==SUPPORTED_VID && snapshot.usb_pid==SUPPORTED_PID ? 127 : 0;
    snapshot.product[0]=0;
    usb_device_info_t info{};
    if (usb_host_device_info(context.device,&info)==ESP_OK && info.str_desc_product) {
        auto raw=reinterpret_cast<const uint8_t *>(info.str_desc_product);
        size_t used=0;
        for (int i=2;i+1<raw[0] && used+1<sizeof(snapshot.product);i+=2) {
            char ch=raw[i];
            snapshot.product[used++]=(!raw[i+1] && ch>=32 && ch<127 && ch!='"' && ch!='\\') ? ch : ' ';
        }
        snapshot.product[used]=0;
        if (char *fw=strstr(snapshot.product," FW:")) *fw=0;
        used=strlen(snapshot.product);
        while (used && snapshot.product[used-1]==' ') snapshot.product[--used]=0;
    }
    snapshot.measurements=0;
    snapshot.condition = context.lost_latched ? PowerCondition::CommunicationLost : PowerCondition::Starting;
    snapshot.data_valid = false;
    snapshot.automatic_restarts = recovery_rtc.restart_total;
    guardian_state_update(snapshot);
    ESP_LOGI(TAG, "USB detectado %04x:%04x", descriptor->idVendor, descriptor->idProduct);

    if (snapshot.hid) {
        if (open_hid(context,descriptor->bMaxPacketSize0)) {
            set_status("leyendo descriptor HID");
        } else {
            set_status("interfaz HID no disponible; reintentando");
            context.close_requested=true;
            context.close_requested_ms=now_ms;
        }
        return;
    }
    if (descriptor->idVendor != SUPPORTED_VID || descriptor->idProduct != SUPPORTED_PID) {
        snapshot.condition = PowerCondition::Fault;
        guardian_state_update(snapshot);
        set_status("dispositivo USB sin controlador compatible");
        return;
    }
    if (usb_host_interface_claim(context.client, context.device, QX_INTERFACE, 0) != ESP_OK) {
        snapshot.condition = PowerCondition::Fault;
        guardian_state_update(snapshot);
        set_status("no se pudo reclamar la interfaz HID/Qx");
        return;
    }
    context.interface_claimed = true;
    if (!allocate_transfers(context)) {
        snapshot.condition = PowerCondition::Fault;
        guardian_state_update(snapshot);
        return;
    }
    context.next_query_ms = now_ms + 250;
    context.overflow_streak = 0;
    set_status("interfaz Cypress preparada; iniciando Q1");
}

// Run on the client core, never inside a callback. Leave the daemon servicing the bus.
static bool enable_port() {
    if (port_enabled) return true;
    port_error=usb_host_lib_set_root_port_power(true);
    if (port_error!=ESP_OK) {
        set_status("USB: error al activar puerto: %s",esp_err_to_name(port_error.load()));
        return false;
    }
    const auto now=monotonic_ms();
    port_enabled=true;
    if (!port_ms) port_ms=unsigned(now);
    stage_base=now-10000;
    set_status("Puerto USB activo; esperando dispositivo");
    return true;
}

static void client_task(void *) {
    UsbClient context = {};
    usb_host_client_config_t config = {
        .is_synchronous = false,
        .max_num_event_msg = 8,
        .async = {
            .client_event_callback = client_event,
            .callback_arg = &context,
        },
    };
    esp_err_t client_result = usb_host_client_register(&config, &context.client);
    if (client_result != ESP_OK) {
        set_status("USB Host activo; cliente no disponible: %s", esp_err_to_name(client_result));
        ESP_LOGE(TAG, "No se pudo registrar el cliente USB: %s", esp_err_to_name(client_result));
        vTaskDelete(nullptr);
        return;
    }
    GuardianSnapshot startup = guardian_state_get();
    startup.automatic_restarts = recovery_rtc.restart_total;
    guardian_state_update(startup);
    publish_disconnected(false);
    update_client_heartbeat();
    int64_t next_scan=0;
    int64_t next_close=0;
    int64_t last_yield=monotonic_ms();
    int64_t empty_since=last_yield;
    client_ready=true;
    int64_t enable_at=last_yield+2000;
    UsbBootPolicy policy;
    bool first_activation=true;
    unsigned enable_failures=0;
    bool post_ota=false;
    int64_t last_stack_check=0;
    bool cycled=false;
    HidRecovery recovery;

    while (true) {
        // A stream of immediately ready events must not starve idle tasks.
        rtc_phase=PHASE_MAGIC+Idle;
        if (monotonic_ms()-last_yield>=100) {
            vTaskDelay(1);
            last_yield=monotonic_ms();
        }
        rtc_phase=PHASE_MAGIC+(context.close_requested ? Drain : Events);
        auto result=usb_host_client_handle_events(context.client, pdMS_TO_TICKS(50));
        if (result!=ESP_OK && result!=ESP_ERR_TIMEOUT) {
            set_status("error de eventos USB: %s",esp_err_to_name(result));
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        const int64_t now_ms = monotonic_ms();
        update_client_heartbeat();
        if (now_ms-last_stack_check>=1000) {
            client_stack=uxTaskGetStackHighWaterMark(nullptr);
            last_stack_check=now_ms;
            usb_host_lib_info_t info{};
            if (usb_host_lib_info(&info)==ESP_OK) device_count=info.num_devices;
        }

        // DEV_GONE takes precedence over all transfer callbacks, including Qx.
        // Never resubmit or free an in-flight buffer during disconnect.
        if (context.close_requested) {
            // DEV_GONE may arrive alongside pending endpoint callbacks.
            // Keep pumping callbacks without resubmitting while the daemon drains.
            rtc_phase=PHASE_MAGIC+Drain;
            if (now_ms-context.close_requested_ms<150) continue;
            if (!context.control_in_flight && !context.input_in_flight && now_ms>=next_close) {
                next_close=now_ms+250;
                if (release_device(context)) {
                    recovery.lost_since=recovery.healthy_since=-1;
                    empty_since=now_ms;
                    cycled=false;
                    next_scan=now_ms+1000;
                    continue;
                }
            }
            if (!maintenance_mode && now_ms-context.close_requested_ms>=RECOVERY_TIMEOUT_MS) {
                automatic_usb_restart(USB_TRANSFER_STATUS_NO_DEVICE);
                context.close_requested_ms=now_ms+30000;
            }
            continue;
        }

        // Drain callbacks on the USB client task; never free a pending transfer.
        // APC sends an interrupt roughly every four seconds even when idle.
        const bool pause=ota_pause==Pause::Requested;
        if (pause || context.restart_host) {
            rtc_phase=PHASE_MAGIC+Close;
            if (!pause && now_ms>=context.drain_deadline) {
                context.restart_host=false;
                set_status("HID: no se pudo finalizar el cierre USB");
            } else if (!context.input_in_flight && !context.control_in_flight && now_ms>=next_close) {
                next_close=now_ms+250;
                if (context.device && release_device(context,true)) context.open_requested=true;
                if (!context.device) {
                    Pause expected=Pause::Requested;
                    if (pause && !ota_pause.compare_exchange_strong(expected,Pause::Stopping)) continue;
                    const bool latched=context.lost_latched;
                    if (usb_host_client_deregister(context.client)==ESP_OK) {
                        client_ready=false;
                        policy.deadline=0;
                        post_ota=false;
                        recovery.lost_since=recovery.healthy_since=-1;
                        context={};
                        publish_disconnected(false);
                        if (!pause) {
                            context.lost_latched=latched;
                            auto state=guardian_state_get();
                            state.condition=PowerCondition::Recovering;
                            guardian_state_update(state);
                            set_status("APC: reiniciando USB Host");
                        } else set_status(manual ? "USB detenido manualmente" : "OTA: deteniendo USB Host");
                        cycle_kind=pause ? HostCycle::Maintenance : HostCycle::HidLoss;
                        cycle_done=false;
                        cycle_requested=true;
                        while (!cycle_done) vTaskDelay(pdMS_TO_TICKS(50));
                        while (usb_host_client_register(&config,&context.client)!=ESP_OK)
                            vTaskDelay(pdMS_TO_TICKS(500));
                        empty_since=monotonic_ms();
                        client_ready=true;
                        enable_at=empty_since+2000;
                        enable_failures=0;
                        cycled=!pause;
                        next_scan=0;
                        publish_disconnected(false);
                        set_status("Buscando dispositivo USB");
                    } else if (!pause) set_status("APC: no se pudo retirar el cliente USB");
                    if (!pause) continue;
                    expected=Pause::Stopping;
                    if (!ota_pause.compare_exchange_strong(expected,Pause::Failed))
                        ota_pause=Pause::Idle;
                }
            }
            continue;
        }
        if (context.device || context.open_requested) {
            policy.deadline=0;
            post_ota=false;
        }
        if (!port_enabled && !context.device) {
            if (!daemon_ready || now_ms<enable_at || maintenance_mode || enable_failures>=3) continue;
            if (policy.step==1 && policy.deadline) {
                if (policy.next(now_ms,true,false)!=UsbBootPolicy::PortOn) continue;
            }
            if (!enable_port()) {
                ++enable_failures;
                enable_at=now_ms+2000;
                continue;
            }
            enable_failures=0;
            if (first_activation) {
                first_activation=false;
                post_ota=expected_ups.valid && expected_ups.vid==0x051d && expected_ups.pid==2;
                policy.start(now_ms,post_ota);
            }
            empty_since=now_ms;
            next_scan=now_ms+250;
        }
        // NEW_DEV is edge-triggered. Reconcile already enumerated devices too,
        // including a reconnect that arrived while the old handle was closing.
        if (!context.device && !context.open_requested && now_ms>=next_scan) {
            rtc_phase=PHASE_MAGIC+Scan;
            next_scan=now_ms+2000;
            uint8_t address=0;
            int count=0;
            if (usb_host_device_addr_list_fill(1,&address,&count)!=ESP_OK) continue;
            if (count && address) {
                context.address=address;
                context.open_requested=true;
            } else if (!count && !cycled && !maintenance_mode && now_ms-empty_since>=15000 &&
                       !context.input_in_flight && !context.control_in_flight) {
                if (post_ota) {
                    auto action=policy.next(now_ms,true,false);
                    if (action==UsbBootPolicy::PortOff) {
                        ++post_attempts;
                        port_error=usb_host_lib_set_root_port_power(false);
                        if (port_error==ESP_OK) {
                            port_enabled=false;
                            enable_at=now_ms+5000;
                            set_status("Post-OTA: puerto USB desactivado durante 5 s");
                        } else {
                            policy.step=2;
                        }
                        continue;
                    }
                    if (action!=UsbBootPolicy::Reinstall) continue;
                    ++post_attempts;
                    post_ota=false;
                }
                // Only the daemon may tear down the host. No handles or callbacks remain.
                if (usb_host_client_deregister(context.client)!=ESP_OK) continue;
                client_ready=false;
                context.client=nullptr;
                cycled=true;
                auto state=guardian_state_get();
                state.condition=PowerCondition::Recovering;
                guardian_state_update(state);
                set_status("Reiniciando controlador USB Host");
                cycle_kind=HostCycle::Empty;
                cycle_done=false;
                cycle_requested=true;
                while (!cycle_done) vTaskDelay(pdMS_TO_TICKS(50));
                while (usb_host_client_register(&config,&context.client)!=ESP_OK)
                    vTaskDelay(pdMS_TO_TICKS(500));
                client_ready=true;
                enable_at=monotonic_ms()+2000;
                publish_disconnected(false);
                next_scan=0;
                continue;
            }
        }
        if (!context.device && context.open_requested) {
            rtc_phase=PHASE_MAGIC+Open;
            next_scan=now_ms+2000;
            open_device(context, now_ms);
            if (context.device) {
                post_ota=false;
                policy.deadline=0;
            }
        }
        if (!context.device || context.close_requested) continue;

        if (context.power_hid) {
            rtc_phase=PHASE_MAGIC+Hid;
            if (now_ms>=stage_base+15000) listen_interrupt(context,now_ms);
            if (now_ms>=stage_base+20000) poll_hid(context,now_ms);
            mark_stale_if_needed(now_ms);
            auto state=guardian_state_get();
            if ((state.data_valid || state.condition==PowerCondition::CommunicationLost) &&
                recovery.observe(now_ms,state.data_valid,!maintenance_mode && ota_pause==Pause::Idle)) {
                context.restart_host=true;
                context.drain_deadline=now_ms+12000;
                ++auto_attempts;
                ++state.recovery_count;
                guardian_state_update(state);
                guardian_record_communication_event(CommunicationEventType::HostRecovery);
                set_status("APC: esperando cierre de transferencias para recuperar USB Host");
            }
            continue;
        }
        rtc_phase=PHASE_MAGIC+Qx;
        if (context.control_event) {
            context.control_event = false;
            if (!context.recovery_pending && context.control_status != USB_TRANSFER_STATUS_COMPLETED) {
                handle_failure(context, context.control_status, now_ms, "fallo SET_REPORT Q1");
            } else if (!context.recovery_pending && context.query_active &&
                       !context.input_in_flight && !submit_input(context)) {
                handle_failure(context, USB_TRANSFER_STATUS_ERROR, now_ms,
                               "no se pudo iniciar la lectura Q1");
            }
        }

        if (context.input_event) {
            context.input_event = false;
            if (context.recovery_pending && context.input_status == USB_TRANSFER_STATUS_CANCELED) {
                // Cancelación solicitada por la propia recuperación.
            } else if (context.input_status == USB_TRANSFER_STATUS_COMPLETED &&
                       append_input(context)) {
                const ReplyResult reply_result = process_reply(context);
                if (reply_result == ReplyResult::Valid) {
                    context.query_active = false;
                    context.overflow_streak = 0;
                    context.probe_index = 0;
                    context.next_query_ms = now_ms + POLL_INTERVAL_MS;
                } else if (reply_result == ReplyResult::CypressEcho) {
                    context.query_active = false;
                    context.probe_index = (context.probe_index + 1) %
                        (sizeof(QX_PROBES) / sizeof(QX_PROBES[0]));
                    context.next_query_ms = now_ms + 200;
                    set_status("eco Cypress recibido; probando consulta %s",
                               QX_PROBES[context.probe_index]);
                } else if (context.query_active && now_ms < context.query_deadline_ms) {
                    if (!submit_input(context)) {
                        handle_failure(context, USB_TRANSFER_STATUS_ERROR, now_ms,
                                       "no se pudo continuar la lectura Q1");
                    }
                } else {
                    handle_failure(context, USB_TRANSFER_STATUS_TIMED_OUT, now_ms,
                                   "respuesta Q1 incompleta");
                }
            } else if (!context.recovery_pending) {
                handle_failure(context, context.input_status, now_ms, "fallo lectura EP81");
            }
        }

        mark_stale_if_needed(now_ms);

        if (context.recovery_pending) {
            if (!context.control_in_flight && !context.input_in_flight) {
                context.recovery_pending = false;
                context.next_query_ms = now_ms + 500;
            } else if (now_ms >= context.recovery_deadline_ms) {
                if (!automatic_usb_restart(USB_TRANSFER_STATUS_TIMED_OUT)) {
                    context.recovery_deadline_ms = now_ms + 30000;
                }
            }
        } else if (context.query_active && now_ms >= context.query_deadline_ms) {
            handle_failure(context, USB_TRANSFER_STATUS_TIMED_OUT, now_ms,
                           "tiempo de respuesta Q1 agotado");
        } else if (context.interface_claimed && !context.query_active &&
                   !context.control_in_flight && !context.input_in_flight &&
                   context.next_query_ms > 0 && now_ms >= context.next_query_ms) {
            if (!begin_query(context, now_ms)) {
                handle_failure(context, USB_TRANSFER_STATUS_ERROR, now_ms,
                               "no se pudo iniciar la consulta Q1");
            }
        }

    }
}

static void usb_start_task(void *) {
    set_status("Diagnóstico: espera inicial USB");
    while (monotonic_ms()<10000) vTaskDelay(pdMS_TO_TICKS(50));
    {
        std::lock_guard<std::mutex> lock(diagnostics_mux);
        boot_hid.host=monotonic_ms();
    }
    usb_host_config_t config{};
    config.root_port_unpowered=true;
    config.intr_flags=ESP_INTR_FLAG_LEVEL1;
    while (true) {
        esp_err_t result = usb_host_install(&config);
        if (result == ESP_OK) {
            set_status("USB Host iniciado; esperando dispositivo");
            ESP_LOGI(TAG, "USB Host iniciado");
            // Keep ISR, daemon and client on the same core; service bus events first.
            if (xTaskCreatePinnedToCore(client_task, "usb_qx", 10240, nullptr, 5, nullptr, 1) != pdPASS ||
                xTaskCreatePinnedToCore(daemon_task, "usb_daemon", 5120, nullptr, 6, nullptr, 1) != pdPASS) {
                set_status("USB Host iniciado; no se pudieron crear las tareas");
                ESP_LOGE(TAG, "No se pudieron crear las tareas USB");
            }
            vTaskDelete(nullptr);
            return;
        }
        set_status("USB ocupado; reintentando: %s", esp_err_to_name(result));
        ESP_LOGW(TAG, "USB ocupado; reintentando: %s", esp_err_to_name(result));
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

// Store only on boot, never write flash from a panic handler.
static void record_boot(esp_reset_reason_t reason, unsigned phase, unsigned bus) {
    struct Entry { uint32_t seq, reason, phase, bus; };
    Entry log[12]{};
    nvs_handle_t handle;
    if (nvs_open("guardian",NVS_READWRITE,&handle)!=ESP_OK) return;
    if (reason==ESP_RST_TASK_WDT && task_magic==0x54574413) {
        char names[32]{};
        for (int i=0;i<15;i++) {
            names[i]=running[0][i];
            names[16+i]=running[1][i];
        }
        char text[64];
        snprintf(text,sizeof(text),"CPU0: %s, CPU1: %s",names,names+16);
        nvs_set_str(handle,"last_twdt",text);
    }
    task_magic=0;
    size_t size=sizeof(log);
    auto err=nvs_get_blob(handle,"boots12",log,&size);
    if (err==ESP_ERR_NVS_NOT_FOUND || (err==ESP_OK && size==sizeof(log))) {
        memmove(log+1,log,sizeof(log)-sizeof(Entry));
        log[0]={log[0].seq+1,unsigned(reason),phase,bus};
        if (nvs_set_blob(handle,"boots12",log,sizeof(log))!=ESP_OK || nvs_commit(handle)!=ESP_OK)
            ESP_LOGW(TAG,"No se pudo guardar el arranque");
    }
    nvs_close(handle);
}

void usb_monitor_start() {
    consume_target();
    static const char *const phases[]={"reposo","eventos","exploración","apertura","cierre","HID","Qx",
        "drenaje de eventos","liberación de interfaz","liberación de transferencias",
        "cierre del dispositivo","registro de desconexión"};
    static_assert(sizeof(phases)/sizeof(phases[0])==PhaseCount);
    const uint32_t index=rtc_phase-PHASE_MAGIC;
    const auto reason=esp_reset_reason();
    static const char *const transitions[]={"sin evento","conexión","abierto","desconexión","liberado"};
    static_assert(sizeof(transitions)/sizeof(transitions[0])==BusCount);
    const uint32_t bus=rtc_bus_event-BUS_MAGIC;
    const bool crash=reason==ESP_RST_PANIC || reason==ESP_RST_TASK_WDT || reason==ESP_RST_INT_WDT;
    record_boot(reason,crash && index<PhaseCount ? index : 255,crash && bus<BusCount ? bus : 255);
    if ((reason==ESP_RST_TASK_WDT || reason==ESP_RST_INT_WDT) && bus<BusCount)
        previous_bus=transitions[bus];
    rtc_bus_event=BUS_MAGIC+NoEvent;
    if ((reason==ESP_RST_TASK_WDT || reason==ESP_RST_INT_WDT) && index<PhaseCount)
        previous_phase=phases[index];
    rtc_phase=PHASE_MAGIC+Idle;
    if (recovery_rtc.magic != RECOVERY_RTC_MAGIC) {
        recovery_rtc = {
            .magic = RECOVERY_RTC_MAGIC,
            .restart_streak = 0,
            .restart_total = 0,
        };
    }
    if (xTaskCreatePinnedToCore(usb_start_task, "usb_start", 3072, nullptr, 3, nullptr, 1) != pdPASS) {
        set_status("no se pudo iniciar la tarea USB Host");
        ESP_LOGE(TAG, "No se pudo iniciar la tarea USB Host");
    }
    if (xTaskCreate(client_watchdog_task, "usb_watchdog", 3072, nullptr, 5, nullptr) != pdPASS) {
        set_status("no se pudo iniciar el supervisor USB");
        ESP_LOGE(TAG, "No se pudo iniciar el supervisor USB");
    }
}
