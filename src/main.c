#include <stdio.h>

#include "pico/stdlib.h"
#include "hardware/gpio.h"
#include "hardware/sync.h"
#include "hardware/pwm.h"
#include "hardware/clocks.h"
#include "hardware/adc.h"

#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"

#include "cloud.h"
#include "log.h"

#define LM35_PIN                26
#define LM35_ADC_INPUT          0
#define FLOW_PIN                14
#define BUZZER_PIN              15
#define RELAY_PIN               27

/* 0 for low-level trigger relay modules, 1 for high-level trigger */
#define RELAY_ACTIVE_LEVEL      1
#define RELAY_TEST_MS           500

/* Variant 26: high temperature AND no coolant flow for more than 10 s -> alarm */
#define TEMP_HIGH_ON_C          30.0f
#define TEMP_HIGH_OFF_C         28.0f
#define FLOW_PRESENT_HZ         5.0f
#define FLOW_RESTORE_WINDOWS    2
#define NO_FLOW_ALARM_MS        10000
#define FLOW_MIN_PULSE_US       2000
#define FLOW_HZ_PER_LPM         7.5f

#define LM35_SAMPLES            64
#define LM35_SETTLE_US          200
#define LM35_V_PER_C            0.010f
#define LM35_MIN_VALID_V        0.020f
#define LM35_MAX_VALID_V        1.500f
#define LM35_MAX_SPREAD_COUNTS  80
#define TEMP_MAX_RATE_C_PER_S   3.0f
#define TEMP_REBASE_READINGS    10
#define TEMP_REBASE_SPREAD_C    1.0f
#define ADC_VREF_V              3.3f
#define ADC_MAX_COUNTS          4096.0f

#define TEMP_PERIOD_MS          1000
#define FLOW_PERIOD_MS          1000
#define STATUS_PERIOD_MS        5000
#define TELEMETRY_PERIOD_MS     2000
#define REMOTE_APPLY_TIMEOUT_MS 2000
#define BEEP_TOGGLE_MS          250
#define TEMP_FAULT_LIMIT        3
#define SELFTEST_TEMP_ATTEMPTS  5

#define BUZZER_FREQ_HZ          2700
#define BUZZER_CLKDIV           4.0f

#define TEMP_TASK_PRIORITY      (tskIDLE_PRIORITY + 2)
#define FLOW_TASK_PRIORITY      (tskIDLE_PRIORITY + 2)
#define ALARM_TASK_PRIORITY     (tskIDLE_PRIORITY + 3)
#define CLOUD_TASK_PRIORITY     (tskIDLE_PRIORITY + 1)
#define TASK_STACK_SIZE         512
#define EVENT_QUEUE_LENGTH      10

typedef enum {
    LM_OK,
    LM_TOO_LOW,
    LM_TOO_HIGH,
    LM_NOISY,
    LM_JUMP,
} lm35_status_t;

typedef enum {
    EVT_TEMPERATURE,
    EVT_TEMP_FAULT,
    EVT_FLOW,
    EVT_REMOTE_ALARM,
} event_type_t;

typedef struct {
    event_type_t type;
    float value;
} sensor_event_t;

static QueueHandle_t event_queue;
static SemaphoreHandle_t remote_applied;
static volatile bool local_alarm_active = false;
static volatile uint32_t flow_pulses = 0;
static volatile uint32_t flow_last_pulse_us = 0;
static uint16_t buzzer_on_level = 0;
static volatile uint16_t buzzer_level = 0;

/* ---------- Buzzer ---------- */

static void buzzer_init(void) {
    gpio_set_function(BUZZER_PIN, GPIO_FUNC_PWM);
    uint slice = pwm_gpio_to_slice_num(BUZZER_PIN);
    uint32_t top = (uint32_t)(clock_get_hz(clk_sys) / (BUZZER_CLKDIV * BUZZER_FREQ_HZ)) - 1;

    pwm_config cfg = pwm_get_default_config();
    pwm_config_set_clkdiv(&cfg, BUZZER_CLKDIV);
    pwm_config_set_wrap(&cfg, (uint16_t)top);
    pwm_init(slice, &cfg, true);

    buzzer_on_level = (uint16_t)(top / 2);
    pwm_set_gpio_level(BUZZER_PIN, 0);
}

static void buzzer_set(bool on) {
    buzzer_level = on ? buzzer_on_level : 0;
    pwm_set_gpio_level(BUZZER_PIN, buzzer_level);
}

/* ---------- LM35 ---------- */

static const char *lm35_status_str(lm35_status_t status) {
    switch (status) {
    case LM_OK:       return "OK";
    case LM_TOO_LOW:  return "signal too low: V not powered (needs 5 V) or S not connected";
    case LM_TOO_HIGH: return "signal too high (> 150 C): S wired to supply or sensor damaged";
    case LM_NOISY:    return "signal unstable: bad contact on S or G wire";
    case LM_JUMP:     return "implausible temperature jump (bad contact on G wire?)";
    }
    return "unknown error";
}

static void lm35_init(void) {
    adc_init();
    adc_gpio_init(LM35_PIN);
    /* LM35 can source but barely sink current; the pull-down discharges noise pumped into the line */
    gpio_pull_down(LM35_PIN);
    adc_select_input(LM35_ADC_INPUT);
}

static float lm35_read_volts(uint16_t *spread) {
    uint32_t sum = 0;
    uint16_t min = 0xFFFF;
    uint16_t max = 0;

    /* The buzzer PWM couples into the LM35 output, so it is muted while sampling */
    uint32_t irq = save_and_disable_interrupts();
    pwm_set_gpio_level(BUZZER_PIN, 0);
    busy_wait_us(LM35_SETTLE_US);

    adc_select_input(LM35_ADC_INPUT);
    for (int i = 0; i < LM35_SAMPLES; i++) {
        uint16_t raw = adc_read();
        sum += raw;
        if (raw < min) {
            min = raw;
        }
        if (raw > max) {
            max = raw;
        }
    }

    pwm_set_gpio_level(BUZZER_PIN, buzzer_level);
    restore_interrupts(irq);

    if (spread) {
        *spread = max - min;
    }
    return (sum / (float)LM35_SAMPLES) * ADC_VREF_V / ADC_MAX_COUNTS;
}

static lm35_status_t lm35_read(float *temp_c, float *volts) {
    uint16_t spread = 0;
    *volts = lm35_read_volts(&spread);

    if (spread > LM35_MAX_SPREAD_COUNTS) {
        return LM_NOISY;
    }
    if (*volts < LM35_MIN_VALID_V) {
        return LM_TOO_LOW;
    }
    if (*volts > LM35_MAX_VALID_V) {
        return LM_TOO_HIGH;
    }

    *temp_c = *volts / LM35_V_PER_C;
    return LM_OK;
}

/* ---------- YF-S201 ---------- */

static void flow_init(void) {
    gpio_init(FLOW_PIN);
    gpio_set_dir(FLOW_PIN, GPIO_IN);
    gpio_disable_pulls(FLOW_PIN);
}

static void gpio_irq_callback(uint gpio, uint32_t events) {
    (void)events;
    if (gpio == FLOW_PIN) {
        uint32_t now = time_us_32();
        if (now - flow_last_pulse_us >= FLOW_MIN_PULSE_US) {
            flow_pulses++;
            flow_last_pulse_us = now;
        }
    }
}

static uint32_t flow_take_pulses(void) {
    uint32_t irq = save_and_disable_interrupts();
    uint32_t pulses = flow_pulses;
    flow_pulses = 0;
    restore_interrupts(irq);
    return pulses;
}

/* ---------- Relay ---------- */

static void relay_energize(bool on) {
    gpio_put(RELAY_PIN, on ? RELAY_ACTIVE_LEVEL : !RELAY_ACTIVE_LEVEL);
}

static void relay_init(void) {
    gpio_init(RELAY_PIN);
    relay_energize(false);
    gpio_set_dir(RELAY_PIN, GPIO_OUT);
}

static void power_set(bool on) {
    relay_energize(on);
    if (on) {
        LOG("RELAY", "equipment power ON (relay energized)");
    } else {
        LOG("RELAY", "equipment power OFF (relay released)");
    }
}

/* ---------- Self-test ---------- */

static bool selftest(void) {
    bool all_ok = true;
    float temp_c = 0.0f;
    float volts = 0.0f;
    lm35_status_t status = LM_TOO_LOW;

    LOG("SELFTEST", "start");

    for (int attempt = 1; attempt <= SELFTEST_TEMP_ATTEMPTS; attempt++) {
        status = lm35_read(&temp_c, &volts);
        if (status == LM_OK) {
            break;
        }
        LOG("SELFTEST", "LM35: attempt %d/%d failed: %s (%.3f V)", attempt, SELFTEST_TEMP_ATTEMPTS,
            lm35_status_str(status), volts);
        sleep_ms(200);
    }
    if (status == LM_OK) {
        LOG("SELFTEST", "LM35: OK, %.3f V = %.2f C", volts, temp_c);
    } else {
        LOG("SELFTEST", "LM35: FAIL, no valid temperature");
        all_ok = false;
    }

    if (gpio_get(FLOW_PIN)) {
        LOG("SELFTEST", "YF-S201: signal line HIGH, sensor is powered and connected");
    } else {
        LOG("SELFTEST", "YF-S201: signal line LOW, cannot confirm the sensor (check 5 V, GND and divider)");
        LOG("SELFTEST", "YF-S201: LOW can also be normal if the rotor stopped in that position");
    }
    LOG("SELFTEST", "YF-S201: full check is possible only with water flow");

    LOG("SELFTEST", "buzzer: test beep 200 ms, you should hear it now");
    buzzer_set(true);
    sleep_ms(200);
    buzzer_set(false);

    LOG("SELFTEST", "relay: switching ON for %d ms, you should hear 2 clicks and see the module LED", RELAY_TEST_MS);
    relay_energize(true);
    sleep_ms(RELAY_TEST_MS);
    relay_energize(false);
    LOG("SELFTEST", "relay: no clicks means wrong wiring or wrong RELAY_ACTIVE_LEVEL");

    if (all_ok) {
        LOG("SELFTEST", "done: all checks passed");
    } else {
        LOG("SELFTEST", "done: some checks FAILED, see above. Monitoring starts anyway and keeps retrying");
    }
    return all_ok;
}

/* ---------- Tasks ---------- */

static void send_event(event_type_t type, float value) {
    sensor_event_t evt = { .type = type, .value = value };
    if (xQueueSend(event_queue, &evt, 0) != pdPASS) {
        LOG("RTOS", "event queue full, event %d dropped", (int)type);
    }
}

static float abs_f(float x) {
    return x < 0.0f ? -x : x;
}

static void temp_task(void *pvParameters) {
    (void)pvParameters;

    TickType_t last_wake = xTaskGetTickCount();
    uint32_t fails = 0;
    bool fault = false;
    bool have_last = false;
    float last_valid = 0.0f;
    float candidate = 0.0f;
    int candidate_count = 0;
    const float max_step = TEMP_MAX_RATE_C_PER_S * TEMP_PERIOD_MS / 1000.0f;

    for (;;) {
        float temp_c = 0.0f;
        float volts = 0.0f;
        lm35_status_t status = lm35_read(&temp_c, &volts);

        if (status == LM_OK && have_last && abs_f(temp_c - last_valid) > max_step) {
            if (candidate_count == 0 || abs_f(temp_c - candidate) > TEMP_REBASE_SPREAD_C) {
                candidate = temp_c;
                candidate_count = 1;
            } else {
                candidate_count++;
            }
            if (candidate_count >= TEMP_REBASE_READINGS) {
                LOG("LM35", "new temperature level accepted after %d stable readings: %.2f C (was %.2f C)",
                    TEMP_REBASE_READINGS, temp_c, last_valid);
            } else {
                LOG("LM35", "jump %.2f C -> %.2f C in %d ms rejected (max %.1f C/s)",
                    last_valid, temp_c, TEMP_PERIOD_MS, TEMP_MAX_RATE_C_PER_S);
                status = LM_JUMP;
            }
        }

        if (status == LM_OK) {
            have_last = true;
            last_valid = temp_c;
            candidate_count = 0;
        }

        if (status == LM_OK) {
            if (fault) {
                LOG("LM35", "recovered after %lu failed readings", (unsigned long)fails);
                fault = false;
            }
            fails = 0;
            send_event(EVT_TEMPERATURE, temp_c);
        } else {
            fails++;
            LOG("LM35", "read error #%lu: %s (%.3f V)", (unsigned long)fails, lm35_status_str(status), volts);
            if (fails == TEMP_FAULT_LIMIT) {
                fault = true;
                LOG("LM35", "FAULT: %d failed readings in a row, temperature is unknown", TEMP_FAULT_LIMIT);
                send_event(EVT_TEMP_FAULT, 0.0f);
            }
        }

        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(TEMP_PERIOD_MS));
    }
}

static void flow_task(void *pvParameters) {
    (void)pvParameters;

    TickType_t last_wake = xTaskGetTickCount();
    flow_take_pulses();

    for (;;) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(FLOW_PERIOD_MS));
        uint32_t pulses = flow_take_pulses();
        float hz = pulses * 1000.0f / FLOW_PERIOD_MS;
        send_event(EVT_FLOW, hz);
    }
}

static void alarm_task(void *pvParameters) {
    (void)pvParameters;

    bool temp_valid = false;
    bool temp_high = false;
    float temp_c = 0.0f;

    bool flow_present = false;
    int flow_windows = 0;
    float flow_hz = 0.0f;
    TickType_t no_flow_since = xTaskGetTickCount();
    bool no_flow_reported = false;

    bool alarm = false;
    bool remote_alarm = false;
    bool outputs_on = false;
    bool remote_pending = false;
    bool buzzer_on = false;
    TickType_t last_status = xTaskGetTickCount();
    TickType_t last_telemetry = xTaskGetTickCount();
    TickType_t next_toggle = 0;
    sensor_event_t evt;

    LOG("ALARM", "no coolant flow assumed at start, timer started");

    for (;;) {
        TickType_t timeout = pdMS_TO_TICKS(STATUS_PERIOD_MS);
        if (outputs_on) {
            int32_t left = (int32_t)(next_toggle - xTaskGetTickCount());
            timeout = left > 0 ? (TickType_t)left : 0;
        }

        if (xQueueReceive(event_queue, &evt, timeout) == pdPASS) {
            switch (evt.type) {
            case EVT_TEMPERATURE:
                if (!temp_valid) {
                    LOG("ALARM", "temperature available: %.2f C", evt.value);
                }
                temp_valid = true;
                temp_c = evt.value;
                if (!temp_high && temp_c > TEMP_HIGH_ON_C) {
                    temp_high = true;
                    LOG("ALARM", "temperature HIGH: %.2f C > %.1f C", temp_c, TEMP_HIGH_ON_C);
                } else if (temp_high && temp_c < TEMP_HIGH_OFF_C) {
                    temp_high = false;
                    LOG("ALARM", "temperature back to normal: %.2f C < %.1f C", temp_c, TEMP_HIGH_OFF_C);
                }
                break;

            case EVT_TEMP_FAULT:
                temp_valid = false;
                LOG("ALARM", "temperature unknown (sensor fault): alarm can not start, an active alarm is kept");
                break;

            case EVT_FLOW:
                flow_hz = evt.value;
                if (flow_hz >= FLOW_PRESENT_HZ) {
                    if (!flow_present && ++flow_windows >= FLOW_RESTORE_WINDOWS) {
                        flow_present = true;
                        flow_windows = 0;
                        no_flow_reported = false;
                        LOG("FLOW", "coolant flow PRESENT: %.1f Hz = %.2f L/min", flow_hz, flow_hz / FLOW_HZ_PER_LPM);
                    }
                } else {
                    flow_windows = 0;
                    if (flow_present) {
                        flow_present = false;
                        no_flow_since = xTaskGetTickCount() - pdMS_TO_TICKS(FLOW_PERIOD_MS);
                        LOG("FLOW", "coolant flow LOST: %.1f Hz < %.1f Hz, no-flow timer started", flow_hz, FLOW_PRESENT_HZ);
                    }
                }
                break;

            case EVT_REMOTE_ALARM:
                remote_alarm = evt.value > 0.5f;
                remote_pending = true;
                LOG("CMD", "server alarm %s", remote_alarm ? "ON" : "OFF");
                break;
            }
        }

        TickType_t now = xTaskGetTickCount();
        uint32_t no_flow_ms = flow_present ? 0 : (uint32_t)((now - no_flow_since) * portTICK_PERIOD_MS);
        bool no_flow_long = !flow_present && no_flow_ms > NO_FLOW_ALARM_MS;
        if (no_flow_long && !no_flow_reported) {
            no_flow_reported = true;
            LOG("FLOW", "no coolant flow for more than %d s", NO_FLOW_ALARM_MS / 1000);
        }

        bool new_alarm = alarm;
        if (!alarm && temp_valid && temp_high && no_flow_long) {
            new_alarm = true;
        } else if (alarm && ((temp_valid && !temp_high) || flow_present)) {
            new_alarm = false;
        }

        if (new_alarm != alarm) {
            alarm = new_alarm;
            local_alarm_active = alarm;
            if (alarm) {
                LOG("ALARM", "local ALARM ON: T = %.2f C > %.1f C and no flow for %lu s",
                    temp_c, TEMP_HIGH_ON_C, (unsigned long)(no_flow_ms / 1000));
            } else {
                LOG("ALARM", "local ALARM OFF: %s", flow_present ? "coolant flow restored" : "temperature back to normal");
            }
        }

        bool want_outputs = alarm || remote_alarm;
        if (want_outputs != outputs_on) {
            outputs_on = want_outputs;
            if (outputs_on) {
                power_set(false);
                buzzer_on = true;
                next_toggle = now + pdMS_TO_TICKS(BEEP_TOGGLE_MS);
            } else {
                power_set(true);
                buzzer_on = false;
            }
            buzzer_set(buzzer_on);
        }
        if (remote_pending) {
            remote_pending = false;
            xSemaphoreGive(remote_applied);
        }

        if (outputs_on && (int32_t)(now - next_toggle) >= 0) {
            buzzer_on = !buzzer_on;
            buzzer_set(buzzer_on);
            next_toggle += pdMS_TO_TICKS(BEEP_TOGGLE_MS);
        }

        if ((now - last_telemetry) >= pdMS_TO_TICKS(TELEMETRY_PERIOD_MS)) {
            last_telemetry = now;
            telemetry_t t = {
                .observed_us = time_us_64(),
                .temp_valid = temp_valid,
                .temp_c = temp_c,
                .flow_hz = flow_hz,
                .flow_lpm = flow_hz / FLOW_HZ_PER_LPM,
                .no_flow_s = no_flow_ms / 1000,
                .alarm = alarm,
                .remote_alarm = remote_alarm,
                .power_on = !outputs_on,
            };
            cloud_submit(&t);
        }

        if ((now - last_status) >= pdMS_TO_TICKS(STATUS_PERIOD_MS)) {
            last_status = now;
            char temp_str[16];
            if (temp_valid) {
                snprintf(temp_str, sizeof(temp_str), "%.2f C", temp_c);
            } else {
                snprintf(temp_str, sizeof(temp_str), "unknown");
            }
            LOG("STATUS", "T = %s, flow = %.1f Hz (%.2f L/min), no flow = %lu s, local alarm = %s, server alarm = %s, power = %s",
                temp_str, flow_hz, flow_hz / FLOW_HZ_PER_LPM, (unsigned long)(no_flow_ms / 1000),
                alarm ? "ON" : "OFF", remote_alarm ? "ON" : "OFF", outputs_on ? "OFF" : "ON");
        }
    }
}

/* Called from the cloud task: hands the server command to the alarm task and waits until it is applied */
static bool remote_alarm_command(bool on, bool *local_alarm) {
    xSemaphoreTake(remote_applied, 0);
    send_event(EVT_REMOTE_ALARM, on ? 1.0f : 0.0f);
    bool applied = xSemaphoreTake(remote_applied, pdMS_TO_TICKS(REMOTE_APPLY_TIMEOUT_MS)) == pdTRUE;
    *local_alarm = local_alarm_active;
    return applied;
}

/* ---------- FreeRTOS hooks ---------- */

void vApplicationStackOverflowHook(TaskHandle_t task, char *task_name) {
    (void)task;
    panic("Stack overflow in task: %s\n", task_name);
}

void vApplicationMallocFailedHook(void) {
    panic("FreeRTOS heap allocation failed\n");
}

/* ---------- main ---------- */

int main(void) {
    stdio_init_all();
    while (!stdio_usb_connected()) {
        sleep_ms(250);
    }

    LOG("SYSTEM", "water-cooling-monitor starting (variant 26: LM35 + YF-S201 + buzzer + relay)");
    LOG("SYSTEM", "alarm if T > %.1f C and no flow (< %.1f Hz) for more than %d s",
        TEMP_HIGH_ON_C, FLOW_PRESENT_HZ, NO_FLOW_ALARM_MS / 1000);
    LOG("SYSTEM", "alarm off if T < %.1f C or flow >= %.1f Hz for %d s",
        TEMP_HIGH_OFF_C, FLOW_PRESENT_HZ, FLOW_RESTORE_WINDOWS);

    relay_init();
    buzzer_init();
    lm35_init();
    flow_init();

    selftest();

    event_queue = xQueueCreate(EVENT_QUEUE_LENGTH, sizeof(sensor_event_t));
    remote_applied = xSemaphoreCreateBinary();
    if (event_queue == NULL || remote_applied == NULL) {
        LOG("SYSTEM", "FATAL: cannot create event queue");
        for (;;) {
        }
    }

    gpio_set_irq_enabled_with_callback(FLOW_PIN, GPIO_IRQ_EDGE_FALL, true, &gpio_irq_callback);

    if (xTaskCreate(alarm_task, "alarm", TASK_STACK_SIZE, NULL, ALARM_TASK_PRIORITY, NULL) != pdPASS ||
        xTaskCreate(temp_task, "temp", TASK_STACK_SIZE, NULL, TEMP_TASK_PRIORITY, NULL) != pdPASS ||
        xTaskCreate(flow_task, "flow", TASK_STACK_SIZE, NULL, FLOW_TASK_PRIORITY, NULL) != pdPASS) {
        LOG("SYSTEM", "FATAL: cannot create tasks");
        for (;;) {
        }
    }

    cloud_start(CLOUD_TASK_PRIORITY, remote_alarm_command);

    power_set(true);
    LOG("SYSTEM", "monitoring started");
    vTaskStartScheduler();

    LOG("SYSTEM", "FATAL: scheduler exited");
    for (;;) {
    }
}
