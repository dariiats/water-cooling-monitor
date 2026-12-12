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
    bool remote_alarm;
    bool power_on;
} telemetry_t;

/* Applies a server alarm command; returns false if it could not be applied in time */
typedef bool (*cloud_command_handler_t)(bool alarm_on, bool *local_alarm);

void cloud_start(UBaseType_t priority, cloud_command_handler_t handler);
void cloud_submit(const telemetry_t *telemetry);

#endif
