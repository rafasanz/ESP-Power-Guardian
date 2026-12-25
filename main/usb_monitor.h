#pragma once

#include <stddef.h>
#include <stdint.h>

struct RawReport {
    uint8_t id, type, status, size, bytes[8];
};
struct RawCycle {
    int64_t ms;
    unsigned count;
    RawReport reports[36];
};
void usb_copy_raw(RawCycle &cycle);

struct HidTrace {
    struct Event {
        int64_t ms;
        uint8_t size, data[64];
    } events[12];
    unsigned inputs, features, errors, feature_errors, endpoint;
    int64_t changed_ms;
    bool armed;
};
void usb_copy_trace(HidTrace &out);

void usb_monitor_start();
bool usb_save_ota_target(uint32_t partition, uint16_t vid, uint16_t pid, bool valid);
void usb_diagnostics(char *out, size_t size);
const char *usb_previous_wdt_phase();
const char *usb_previous_bus_event();
size_t usb_report_descriptor(unsigned char *out);
void usb_monitor_resume_after_ota();
bool usb_ota_active();
bool usb_manual_control(bool start);
bool usb_manual_stopped();
void usb_request_extra();
struct BootHid {
    struct Packet { uint32_t ms; uint8_t size, data[8]; };
    Packet packets[64];
    unsigned count;
    uint32_t host, opened, interrupt, descriptor, first_query, normal, ac, discharge;
};
void usb_boot_copy(BootHid &out);
bool usb_monitor_pause_for_ota();
void usb_monitor_copy_status(char *output, size_t output_size);
void usb_monitor_copy_reply(char *output, size_t output_size);
