#pragma once
#include <stdint.h>

struct UsbBootPolicy {
    enum Action { Wait, PortOff, PortOn, Reinstall };
    int64_t deadline=0;
    unsigned step=0;
    void start(int64_t now, bool expected) {
        deadline=expected ? now+30000 : 0;
        step=0;
    }
    Action next(int64_t now, bool empty, bool maintenance) {
        if (!empty || maintenance) deadline=0;
        if (!deadline || now<deadline) return Wait;
        if (step==0) { step++; deadline=now+5000; return PortOff; }
        if (step==1) { step++; deadline=now+15000; return PortOn; }
        deadline=0;
        return Reinstall;
    }
};
