#ifndef CLOUD_H
#define CLOUD_H

#include <stdbool.h>
#include <stdint.h>

#include "FreeRTOS.h"

typedef struct {
    uint64_t observed_us;
    bool temp_valid;
    float temp_c;
    float flow_hz;
    float flow_lpm;
    uint32_t no_flow_s;
    bool alarm;
    bool power_on;
} telemetry_t;

void cloud_start(UBaseType_t priority);
void cloud_submit(const telemetry_t *telemetry);

#endif
