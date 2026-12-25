#pragma once
#include <stdint.h>

// Client-task state, deliberately independent of the lifetime of a USB handle.
struct HidRecovery {
    int64_t lost_since=-1, healthy_since=-1;
    bool attempted=false;

    bool observe(int64_t now, bool valid, bool enabled) {
        if (valid) {
            lost_since=-1;
            if (healthy_since<0) healthy_since=now;
            if (now-healthy_since>=60000) attempted=false;
            return false;
        }
        healthy_since=-1;
        if (lost_since<0) lost_since=now;
        if (!enabled || attempted || now-lost_since<30000) return false;
        attempted=true;
        return true;
    }
};
