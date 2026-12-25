#pragma once
#include "guardian_state.h"
#include <cstring>

// HID Power Device (0x84) and Battery System (0x85). Only read reports.
struct HidPower {
    enum Metric { InputV, OutputV, BatteryV, Frequency, Load, Charge, Runtime,
                  Ac, Discharge, Low,
                  Charging, Present, Replace, Overload, Shutdown, Expired, Lost, Unregulated,
                  Nominal, TransferLow, TransferHigh, Watts, RuntimeLow, Count };
    static constexpr const char *names[] = {
        "charging", "battery_present", "replace_battery", "overload", "shutdown_imminent", "runtime_expired", "internal_comm_lost", "unregulated", "input_nominal", "transfer_low", "transfer_high", "nominal_watts", "runtime_low"
    };
    static constexpr const char *nut_keys[] = {
        "input.voltage.nominal", "input.transfer.low", "input.transfer.high", "ups.realpower.nominal", "battery.runtime.low"
    };
    struct Field {
        uint16_t offset;
        uint8_t bits, id, type;
        int exponent;
    } fields[Count];
    uint16_t lengths[2][256]; // Input and Feature, in bits, excluding ID
    int values[Count];
    unsigned seen;
    int cursor;

    static int metric(unsigned usage, unsigned path) {
        switch (usage) {
            case 0x850044: return Charging;
            case 0x8500d1: return Present;
            case 0x85004b: return Replace;
            case 0x840065: return Overload;
            case 0x840069: return Shutdown;
            case 0x850043: return Expired;
            case 0x840073: return Lost;
            case 0x8500db: return Unregulated;
            case 0x840040: return path == 0x1a ? Nominal : -1;
            case 0x840053: return TransferLow;
            case 0x840054: return TransferHigh;
            case 0x840044: return Watts;
            case 0x85002a: return RuntimeLow;
            case 0x8500d0: return Ac;
            case 0x850045: return Discharge;
            case 0x850042: return Low;
            case 0x850066: return Charge;
            case 0x850068: return Runtime;
            case 0x840035: return Load;
            case 0x840032: return path == 0x1a ? Frequency : -1;
            case 0x840030:
                if (path == 0x1a) return InputV;
                if (path == 0x1c) return OutputV;
                if (path == 0x24 || path == 0x10 || path == 0x12) return BatteryV;
        }
        return -1;
    }

    bool parse(const uint8_t *p, int n) {
        *this = {};
        struct Globals { unsigned page, size, count, id, unit; int exp; } g{}, stack[8];
        unsigned usages[64], paths[24]{};
        unsigned depth=0, sp=0, used=0;
        for (int i=0; i<n;) {
            unsigned tag=p[i++], len=tag & 3, v=0;
            if (len==3) len=4;
            if (tag==254 || i+int(len)>n) return false;
            for (unsigned j=0;j<len;j++) v |= unsigned(p[i++]) << (8*j);
            tag &= 0xfc;
            switch (tag) {
                case 0x04: g.page=v; break;
                case 0x54: g.exp=int(v & 15); if (g.exp>=8) g.exp-=16; break;
                case 0x64: g.unit=v; break;
                case 0x74: g.size=v; break;
                case 0x84: if (v>255) return false; g.id=v; break;
                case 0x94: g.count=v; break;
                case 0xa4: if (sp==8) return false; stack[sp++]=g; break;
                case 0xb4: if (!sp) return false; g=stack[--sp]; break;
                case 0x08:
                    if (used==64) return false;
                    usages[used++]=len==4 ? v : (g.page<<16)|v;
                    break;
                case 0xa0: {
                    if (depth>=23) return false;
                    unsigned u=used ? usages[0] : 0;
                    paths[depth+1]=paths[depth];
                    ++depth;
                    if (u==0x84001a || u==0x84001c || u==0x840024 ||
                        u==0x840010 || u==0x840012) paths[depth]=u & 255;
                    break;
                }
                case 0xc0: if (!depth) return false; --depth; break;
                case 0x80:
                case 0xb0: {
                    uint8_t type=tag==0xb0 ? 3 : 1;
                    auto &offset=lengths[type/2][g.id];
                    if (g.count>4096 || g.size>4096 || offset+g.size*g.count>8192) return false;
                    for (unsigned j=0;j<g.count;j++,offset+=g.size) {
                        if (j>=used || (v&1) || !g.size || g.size>31) continue;
                        int k=metric(usages[j],paths[depth]);
                        if (k<0 || fields[k].type>=type) continue;
                        // HID uses centimetres and grams for SI voltage.
                        int exp=g.exp - ((g.unit==0xf0d121 || g.unit==0xd121) ? 7 : 0);
                        fields[k]={offset,uint8_t(g.size),uint8_t(g.id),type,exp};
                    }
                    break;
                }
            }
            if ((tag&12)==0) used=0;
        }
        return !depth && (fields[Ac].bits || fields[Discharge].bits);
    }

    int bytes() const {
        auto f=fields[cursor];
        return (lengths[f.type/2][f.id]+7)/8 + (f.id!=0);
    }
    // Only slow metrics may survive a poll boundary. Never reuse AC, Lost or alarms.
    void start_cycle(bool secondary, bool nominal) {
        constexpr unsigned slow=(1u<<Load)|(1u<<Frequency)|(1u<<OutputV);
        constexpr unsigned fixed=((1u<<Count)-1) & ~((1u<<Nominal)-1);
        seen &= (secondary ? 0u : slow) | (nominal ? 0u : fixed);
        for (int k=0;k<Count;k++) if (!(seen & (1u<<k))) values[k]=0;
        cursor=0;
    }
    bool next() {
        for (;cursor<Count;cursor++)
            if (fields[cursor].bits && !(seen & (1u<<cursor))) return true;
        return false;
    }
    void read(const uint8_t *p,int n) {
        auto report=fields[cursor];
        if (n<bytes() || (report.id && *p++!=report.id)) return;
        for (int k=0;k<Count;k++) {
            auto f=fields[k];
            if (f.type!=report.type || f.id!=report.id) continue;
            int raw=0;
            for (int b=0;b<f.bits;b++) {
                int bit=f.offset+b;
                raw |= ((p[bit/8]>>(bit%8))&1)<<b;
            }
            values[k]=raw;
            seen |= 1u<<k;
        }
    }
    float scaled(int k) const {
        float v=values[k];
        for (int e=fields[k].exponent;e>0;e--) v*=10;
        for (int e=fields[k].exponent;e<0;e++) v/=10;
        return v;
    }
    bool sample(GuardianSnapshot &s) const {
        if (!(seen & (1u<<(fields[Ac].bits ? Ac : Discharge)))) return false;
        bool battery=fields[Ac].bits ? !values[Ac] : values[Discharge];
        s.condition=!battery ? PowerCondition::Online :
            ((seen & (1u<<Low)) && values[Low] ? PowerCondition::LowBattery : PowerCondition::OnBattery);
        s.measurements=seen & 127;
        s.flags=seen;
        s.capabilities=0;
        for (int k=0;k<=Runtime;k++) if (fields[k].bits) s.capabilities |= 1u<<k;
        for (int k=Charging;k<Count;k++) {
            float value=scaled(k);
            if (value>100000 || (k<Nominal && value>1)) s.flags &= ~(1u<<k);
            s.extra[k-Charging]=(s.flags & (1u<<k)) ? int(value+0.5f) : 0;
        }
        s.input_voltage=scaled(InputV);
        s.output_voltage=scaled(OutputV);
        s.battery_voltage=scaled(BatteryV);
        s.frequency=scaled(Frequency);
        s.load_percent=values[Load];
        s.battery_percent=values[Charge];
        s.runtime_seconds=values[Runtime];
        // Discard implausible values independently of the mains status.
        if (s.input_voltage>500) { s.input_voltage=0; s.measurements &= ~(1u<<InputV); }
        if (s.output_voltage>500) { s.output_voltage=0; s.measurements &= ~(1u<<OutputV); }
        if (s.battery_voltage>600) { s.battery_voltage=0; s.measurements &= ~(1u<<BatteryV); }
        if (s.frequency>100) { s.frequency=0; s.measurements &= ~(1u<<Frequency); }
        if (s.battery_percent>100) { s.battery_percent=0; s.measurements &= ~(1u<<Charge); }
        if (s.load_percent>200) { s.load_percent=0; s.measurements &= ~(1u<<Load); }
        return true;
    }
};
