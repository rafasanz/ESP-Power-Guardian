#pragma once
#include "hid_power.h"
#include <string>

namespace ups {
inline const char *manufacturer(const GuardianSnapshot &s) {
    if (s.hid) return "APC";
    return s.capabilities ? "Salicru" : "ESP Power Guardian";
}
inline const char *model(const GuardianSnapshot &s) {
    if (s.hid) {
        if (!strcmp(s.product,"Back-UPS XS 700U")) return "Back-UPS XS 700U";
        return *s.product ? s.product : "APC USB HID";
    }
    return s.capabilities ? "SPS ONE" : "ESP32-S3 UPS Gateway";
}
// Bind once per gateway. USB metadata is transient, NUT identifiers are not.
inline bool bind_identity(NutIdentity &id, const GuardianSnapshot &s) {
    if (*id.manufacturer) return false;
    if (s.hid) {
        if (!*s.product || s.usb_vid!=0x051d || s.usb_pid!=2) return false;
    } else if (!s.data_valid || !s.capabilities) return false;
    static_assert(sizeof(id.model)>=sizeof(s.product));
    strcpy(id.manufacturer,manufacturer(s));
    strcpy(id.model,model(s));
    return true;
}
inline bool has(const GuardianSnapshot &s,int k) {
    return s.data_valid && s.hid && (s.flags & (1u<<k));
}
inline int value(const GuardianSnapshot &s,int k) {
    return s.extra[k-HidPower::Charging];
}
inline bool communication_lost(const GuardianSnapshot &s) {
    return s.hid && (s.flags & (1u<<HidPower::Lost)) && value(s,HidPower::Lost);
}
inline std::string alarm(const GuardianSnapshot &s) {
    if (communication_lost(s)) return "Comunicación interna del SAI perdida";
    if (!s.data_valid) return "Sin datos del SAI";
    std::string result;
    auto add=[&](const char *msg) {
        if (!result.empty()) result+=", ";
        result+=msg;
    };
    if (s.condition==PowerCondition::Fault) add("Fallo del SAI");
    if (s.condition==PowerCondition::LowBattery) add("Batería baja");
    using H=HidPower;
    if (has(s,H::Present) && !value(s,H::Present)) add("Sin batería");
    if (has(s,H::Replace) && value(s,H::Replace)) add("Sustituir batería");
    if (has(s,H::Overload) && value(s,H::Overload)) add("Sobrecarga");
    if (has(s,H::Shutdown) && value(s,H::Shutdown)) add("Apagado inminente");
    if (has(s,H::Expired) && value(s,H::Expired)) add("Autonomía baja");
    if (has(s,H::Unregulated) && value(s,H::Unregulated)) add("Tensión sin regular");
    if (result.empty() && s.hid && (!has(s,H::Present) || !has(s,H::Overload) || !has(s,H::Replace)))
        return "Diagnóstico parcial";
    return result.empty() ? "Sin alarmas" : result;
}
}
