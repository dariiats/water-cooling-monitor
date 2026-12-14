#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "pico/rand.h"
#include "hardware/sync.h"

#include "lwip/dns.h"
#include "lwip/netif.h"
#include "lwip/apps/mqtt.h"
#include "lwip/apps/sntp.h"

#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"

#include "cloud.h"
#include "log.h"
#include "secrets.h"

#define CLOUD_TASK_STACK_SIZE   2048
#define TELEMETRY_QUEUE_LENGTH  30
#define WIFI_CONNECT_TIMEOUT_MS 15000
#define DNS_TIMEOUT_MS          10000
#define MQTT_CONNECT_TIMEOUT_MS 10000
#define RETRY_DELAY_MS          5000
#define CLOUD_POLL_MS           100
#define MQTT_KEEP_ALIVE_S       30
#define MQTT_QOS                1
#define SCHEMA_VERSION          1
#define NTP_SERVER              "pool.ntp.org"
#define TB_TELEMETRY_TOPIC      "v1/devices/me/telemetry"
#define TB_RPC_REQUEST_TOPIC    "v1/devices/me/rpc/request/+"
#define TB_RPC_REQUEST_PREFIX   "v1/devices/me/rpc/request/"
#define TB_RPC_RESPONSE_PREFIX  "v1/devices/me/rpc/response/"
#define PAYLOAD_MAX_LEN         640
#define RPC_SLOTS               4
#define RPC_PAYLOAD_MAX         384
#define CMD_HISTORY_LEN         8
#define CMD_ID_MAX              40

typedef struct {
    uint32_t seq;
    telemetry_t data;
} event_t;

static QueueHandle_t telemetry_queue;
static uint32_t next_seq = 1;
static uint32_t boot_id;

static mqtt_client_t *mqtt;
static ip_addr_t broker_ip;
static volatile bool dns_done = false;
static volatile bool dns_ok = false;
static volatile bool mqtt_connecting = false;
static volatile bool mqtt_connected = false;
static volatile bool mqtt_status_changed = false;
static volatile mqtt_connection_status_t mqtt_last_status = MQTT_CONNECT_DISCONNECTED;
static volatile uint32_t pub_acked = 0;
static volatile uint32_t pub_failed = 0;
static volatile uint32_t pub_failed_seq = 0;

typedef struct {
    volatile bool ready;
    bool overflow;
    uint32_t request_id;
    uint16_t len;
    char payload[RPC_PAYLOAD_MAX + 1];
} rpc_slot_t;

typedef struct {
    char command_id[CMD_ID_MAX];
    char action[16];
    char status[16];
    char ack_at[48];
} cmd_record_t;

static rpc_slot_t rpc_slots[RPC_SLOTS];
static volatile int rpc_filling = -1;
static volatile uint32_t rpc_dropped = 0;
static volatile bool sub_done = false;
static volatile err_t sub_result = ERR_OK;

static cmd_record_t cmd_history[CMD_HISTORY_LEN];
static int cmd_history_next = 0;
static cloud_command_handler_t command_handler;

static volatile bool time_synced = false;
static volatile uint64_t sync_utc_us = 0;
static volatile uint64_t sync_mono_us = 0;

/* ---------- Time (SNTP) ---------- */

void cloud_sntp_set_time(uint32_t sec, uint32_t us) {
    uint64_t utc = (uint64_t)sec * 1000000ull + us;
    uint64_t mono = time_us_64();
    uint32_t irq = save_and_disable_interrupts();
    sync_utc_us = utc;
    sync_mono_us = mono;
    time_synced = true;
    restore_interrupts(irq);
}

static bool utc_from_mono(uint64_t mono_us, uint64_t *utc_us) {
    if (!time_synced) {
        return false;
    }
    uint32_t irq = save_and_disable_interrupts();
    uint64_t base_utc = sync_utc_us;
    uint64_t base_mono = sync_mono_us;
    restore_interrupts(irq);
    *utc_us = base_utc + (mono_us - base_mono);
    return true;
}

static void format_iso8601(uint64_t utc_us, char *buf, size_t len) {
    time_t sec = (time_t)(utc_us / 1000000ull);
    unsigned ms = (unsigned)((utc_us / 1000ull) % 1000ull);
    struct tm tm;
    gmtime_r(&sec, &tm);
    snprintf(buf, len, "%04d-%02d-%02dT%02d:%02d:%02d.%03uZ",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ms);
}

/* ---------- lwIP callbacks (run in the cyw43 background context, no logging here) ---------- */

static void dns_found_cb(const char *name, const ip_addr_t *ipaddr, void *arg) {
    (void)name;
    (void)arg;
    if (ipaddr) {
        broker_ip = *ipaddr;
        dns_ok = true;
    } else {
        dns_ok = false;
    }
    dns_done = true;
}

static void mqtt_connection_cb(mqtt_client_t *client, void *arg, mqtt_connection_status_t status) {
    (void)client;
    (void)arg;
    mqtt_last_status = status;
    mqtt_connected = (status == MQTT_CONNECT_ACCEPTED);
    mqtt_connecting = false;
    mqtt_status_changed = true;
}

static void mqtt_sub_cb(void *arg, err_t result) {
    (void)arg;
    sub_result = result;
    sub_done = true;
}

static void mqtt_incoming_publish_cb(void *arg, const char *topic, u32_t tot_len) {
    (void)arg;
    rpc_filling = -1;
    size_t prefix_len = strlen(TB_RPC_REQUEST_PREFIX);
    if (strncmp(topic, TB_RPC_REQUEST_PREFIX, prefix_len) != 0) {
        return;
    }
    for (int i = 0; i < RPC_SLOTS; i++) {
        if (!rpc_slots[i].ready) {
            rpc_slots[i].request_id = (uint32_t)strtoul(topic + prefix_len, NULL, 10);
            rpc_slots[i].len = 0;
            rpc_slots[i].overflow = tot_len > RPC_PAYLOAD_MAX;
            rpc_filling = i;
            return;
        }
    }
    rpc_dropped++;
}

static void mqtt_incoming_data_cb(void *arg, const u8_t *data, u16_t len, u8_t flags) {
    (void)arg;
    if (rpc_filling < 0) {
        return;
    }
    rpc_slot_t *slot = &rpc_slots[rpc_filling];
    if (!slot->overflow) {
        uint16_t room = RPC_PAYLOAD_MAX - slot->len;
        uint16_t n = len < room ? len : room;
        memcpy(slot->payload + slot->len, data, n);
        slot->len += n;
    }
    if (flags & MQTT_DATA_FLAG_LAST) {
        slot->payload[slot->len] = '\0';
        slot->ready = true;
        rpc_filling = -1;
    }
}

static void mqtt_publish_cb(void *arg, err_t result) {
    if (result == ERR_OK) {
        pub_acked++;
    } else {
        pub_failed_seq = (uint32_t)(uintptr_t)arg;
        pub_failed++;
    }
}

/* ---------- Connection steps ---------- */

static bool wait_flag(volatile bool *flag, bool expected, uint32_t timeout_ms) {
    for (uint32_t waited = 0; *flag != expected && waited < timeout_ms; waited += CLOUD_POLL_MS) {
        vTaskDelay(pdMS_TO_TICKS(CLOUD_POLL_MS));
    }
    return *flag == expected;
}

static bool wifi_link_up(void) {
    return cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA) == CYW43_LINK_UP;
}

static bool wifi_connect(void) {
    LOG("WIFI", "connecting to \"%s\" (2.4 GHz only)...", WIFI_SSID);
    int rc = cyw43_arch_wifi_connect_timeout_ms(WIFI_SSID, WIFI_PASSWORD, CYW43_AUTH_WPA2_AES_PSK,
                                                WIFI_CONNECT_TIMEOUT_MS);
    if (rc != 0) {
        LOG("WIFI", "connect failed (error %d): check SSID, password and that the network is 2.4 GHz", rc);
        return false;
    }
    LOG("WIFI", "connected, IP %s", ip4addr_ntoa(netif_ip4_addr(&cyw43_state.netif[CYW43_ITF_STA])));
    return true;
}

static void sntp_start(void) {
    cyw43_arch_lwip_begin();
    sntp_setoperatingmode(SNTP_OPMODE_POLL);
    sntp_setservername(0, NTP_SERVER);
    sntp_init();
    cyw43_arch_lwip_end();
    LOG("TIME", "SNTP started, server %s", NTP_SERVER);
}

/* lwIP rejects mqtt_client_connect() with ERR_ISCONN until the old attempt is closed */
static void mqtt_reset(void) {
    cyw43_arch_lwip_begin();
    mqtt_disconnect(mqtt);
    cyw43_arch_lwip_end();
    mqtt_connecting = false;
    mqtt_connected = false;
}

static bool mqtt_connect_broker(void) {
    dns_done = false;
    dns_ok = false;
    cyw43_arch_lwip_begin();
    err_t err = dns_gethostbyname(TB_MQTT_HOST, &broker_ip, dns_found_cb, NULL);
    cyw43_arch_lwip_end();
    if (err == ERR_OK) {
        dns_ok = true;
        dns_done = true;
    } else if (err != ERR_INPROGRESS) {
        LOG("MQTT", "DNS request for %s failed (err %d)", TB_MQTT_HOST, err);
        return false;
    }
    if (!wait_flag(&dns_done, true, DNS_TIMEOUT_MS) || !dns_ok) {
        LOG("MQTT", "DNS: cannot resolve %s", TB_MQTT_HOST);
        return false;
    }

    struct mqtt_connect_client_info_t info;
    memset(&info, 0, sizeof(info));
    info.client_id = DEVICE_ID;
    info.client_user = TB_ACCESS_TOKEN;
    info.keep_alive = MQTT_KEEP_ALIVE_S;

    LOG("MQTT", "connecting to %s (%s:%d)...", TB_MQTT_HOST, ipaddr_ntoa(&broker_ip), TB_MQTT_PORT);
    mqtt_connecting = true;
    mqtt_status_changed = false;
    cyw43_arch_lwip_begin();
    err = mqtt_client_connect(mqtt, &broker_ip, TB_MQTT_PORT, mqtt_connection_cb, NULL, &info);
    cyw43_arch_lwip_end();
    if (err != ERR_OK) {
        mqtt_connecting = false;
        LOG("MQTT", "connect request failed (err %d)", err);
        return false;
    }

    if (!wait_flag(&mqtt_connecting, false, MQTT_CONNECT_TIMEOUT_MS)) {
        LOG("MQTT", "no answer from broker in %d s", MQTT_CONNECT_TIMEOUT_MS / 1000);
        mqtt_reset();
        return false;
    }
    mqtt_status_changed = false;
    if (!mqtt_connected) {
        LOG("MQTT", "connection refused, status %d (5 = wrong access token)", (int)mqtt_last_status);
        mqtt_reset();
        return false;
    }
    LOG("MQTT", "connected to ThingsBoard Cloud as %s", DEVICE_ID);

    sub_done = false;
    cyw43_arch_lwip_begin();
    mqtt_set_inpub_callback(mqtt, mqtt_incoming_publish_cb, mqtt_incoming_data_cb, NULL);
    err = mqtt_subscribe(mqtt, TB_RPC_REQUEST_TOPIC, 1, mqtt_sub_cb, NULL);
    cyw43_arch_lwip_end();
    if (err != ERR_OK || !wait_flag(&sub_done, true, MQTT_CONNECT_TIMEOUT_MS) || sub_result != ERR_OK) {
        LOG("MQTT", "subscribe to server commands failed (err %d), reconnecting", err != ERR_OK ? err : sub_result);
        cyw43_arch_lwip_begin();
        mqtt_disconnect(mqtt);
        cyw43_arch_lwip_end();
        mqtt_connected = false;
        return false;
    }
    LOG("MQTT", "subscribed to server commands (%s)", TB_RPC_REQUEST_TOPIC);
    return true;
}

/* ---------- Server commands (RPC) ---------- */

/* Minimal extraction of a string value; command payloads are flat and generated by our rule chain */
static bool json_get_string(const char *json, const char *key, char *out, size_t out_len) {
    char pattern[40];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(json, pattern);
    if (p == NULL) {
        return false;
    }
    p += strlen(pattern);
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p++ != ':') {
        return false;
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p++ != '"') {
        return false;
    }
    size_t n = 0;
    while (*p != '\0' && *p != '"' && n + 1 < out_len) {
        out[n++] = *p++;
    }
    if (*p != '"') {
        return false;
    }
    out[n] = '\0';
    return true;
}

static int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static bool parse_iso8601_ms(const char *s, uint64_t *utc_ms) {
    int y, mo, d, h, mi, se;
    if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &se) != 6 ||
        mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 60) {
        return false;
    }
    unsigned ms = 0;
    const char *dot = strchr(s, '.');
    if (dot != NULL) {
        for (int i = 1, scale = 100; i <= 3 && dot[i] >= '0' && dot[i] <= '9'; i++, scale /= 10) {
            ms += (unsigned)(dot[i] - '0') * scale;
        }
    }
    int64_t days = days_from_civil(y, (unsigned)mo, (unsigned)d);
    int64_t sec = days * 86400 + h * 3600 + mi * 60 + se;
    if (sec < 0) {
        return false;
    }
    *utc_ms = (uint64_t)sec * 1000ull + ms;
    return true;
}

static cmd_record_t *cmd_history_find(const char *command_id) {
    for (int i = 0; i < CMD_HISTORY_LEN; i++) {
        if (cmd_history[i].command_id[0] != '\0' && strcmp(cmd_history[i].command_id, command_id) == 0) {
            return &cmd_history[i];
        }
    }
    return NULL;
}

static cmd_record_t *cmd_history_add(const char *command_id, const char *action, const char *status,
                                     const char *ack_at) {
    cmd_record_t *rec = &cmd_history[cmd_history_next];
    cmd_history_next = (cmd_history_next + 1) % CMD_HISTORY_LEN;
    snprintf(rec->command_id, sizeof(rec->command_id), "%s", command_id);
    snprintf(rec->action, sizeof(rec->action), "%s", action);
    snprintf(rec->status, sizeof(rec->status), "%s", status);
    snprintf(rec->ack_at, sizeof(rec->ack_at), "%s", ack_at);
    return rec;
}

static void rpc_respond(uint32_t request_id, const char *command_id, const char *action, const char *status,
                        const char *ack_at, const char *reason, bool local_alarm, bool duplicate) {
    char topic[64];
    char payload[320];
    snprintf(topic, sizeof(topic), TB_RPC_RESPONSE_PREFIX "%lu", (unsigned long)request_id);
    int len = snprintf(payload, sizeof(payload),
        "{\"command_id\":\"%s\",\"device_id\":\"%s\",\"action\":\"%s\",\"status\":\"%s\","
        "\"ack_at\":\"%s\",\"duplicate\":%s,\"local_alarm\":%s,\"reason\":\"%s\"}",
        command_id, DEVICE_ID, action, status, ack_at, duplicate ? "true" : "false",
        local_alarm ? "true" : "false", reason);
    if (len <= 0 || len >= (int)sizeof(payload)) {
        LOG("CMD", "ACK for request %lu is too long, not sent", (unsigned long)request_id);
        return;
    }

    cyw43_arch_lwip_begin();
    err_t err = mqtt_publish(mqtt, topic, payload, (u16_t)len, MQTT_QOS, 0, NULL, NULL);
    cyw43_arch_lwip_end();
    if (err != ERR_OK) {
        LOG("CMD", "ACK for %s not sent (err %d)", command_id, err);
        return;
    }
    LOG("CMD", "ACK sent: %s %s -> %s%s", command_id, action, status, duplicate ? " (duplicate)" : "");
}

static void now_iso8601(char *buf, size_t len) {
    uint64_t utc_us = 0;
    if (utc_from_mono(time_us_64(), &utc_us)) {
        format_iso8601(utc_us, buf, len);
    } else {
        snprintf(buf, len, "unknown");
    }
}

static void handle_rpc(const rpc_slot_t *slot) {
    char method[24] = "";
    char command_id[CMD_ID_MAX] = "";
    char expires_at[48] = "";
    char device_id[48] = "";
    char ack_at[48];

    if (slot->overflow) {
        now_iso8601(ack_at, sizeof(ack_at));
        LOG("CMD", "request %lu rejected: payload longer than %d bytes", (unsigned long)slot->request_id, RPC_PAYLOAD_MAX);
        rpc_respond(slot->request_id, "", "", "rejected", ack_at, "payload too long", false, false);
        return;
    }

    json_get_string(slot->payload, "method", method, sizeof(method));
    json_get_string(slot->payload, "command_id", command_id, sizeof(command_id));
    json_get_string(slot->payload, "expires_at", expires_at, sizeof(expires_at));
    json_get_string(slot->payload, "device_id", device_id, sizeof(device_id));
    LOG("CMD", "request %lu: method=%s command_id=%s expires_at=%s",
        (unsigned long)slot->request_id, method, command_id, expires_at);

    if (command_id[0] == '\0') {
        now_iso8601(ack_at, sizeof(ack_at));
        rpc_respond(slot->request_id, "", method, "rejected", ack_at, "missing command_id", false, false);
        return;
    }

    cmd_record_t *seen = cmd_history_find(command_id);
    if (seen != NULL) {
        LOG("CMD", "%s already processed (%s), not executed again", command_id, seen->status);
        rpc_respond(slot->request_id, seen->command_id, seen->action, seen->status, seen->ack_at,
                    "duplicate command_id", false, true);
        return;
    }

    const char *status = "applied";
    const char *reason = "";
    bool local_alarm = false;
    bool on = strcmp(method, "alarm_on") == 0;
    uint64_t expires_ms = 0;
    uint64_t now_utc_us = 0;

    if (!on && strcmp(method, "alarm_off") != 0) {
        status = "rejected";
        reason = "unknown method";
    } else if (device_id[0] != '\0' && strcmp(device_id, DEVICE_ID) != 0) {
        status = "rejected";
        reason = "device_id mismatch";
    } else if (!parse_iso8601_ms(expires_at, &expires_ms)) {
        status = "rejected";
        reason = "bad expires_at";
    } else if (!utc_from_mono(time_us_64(), &now_utc_us)) {
        status = "rejected";
        reason = "device time not synchronized";
    } else if (now_utc_us / 1000ull > expires_ms) {
        status = "expired";
        reason = "command expired before it was applied";
    } else if (command_handler == NULL || !command_handler(on, &local_alarm)) {
        status = "failed";
        reason = "alarm task did not apply the command in time";
    }

    now_iso8601(ack_at, sizeof(ack_at));
    if (strcmp(status, "applied") != 0) {
        LOG("CMD", "%s %s not applied: %s", command_id, method, reason);
    }
    cmd_record_t *rec = cmd_history_add(command_id, method, status, ack_at);
    rpc_respond(slot->request_id, rec->command_id, rec->action, rec->status, rec->ack_at, reason, local_alarm, false);
}

/* ---------- Telemetry ---------- */

static bool publish_event(const event_t *e) {
    uint64_t utc_us;
    if (!utc_from_mono(e->data.observed_us, &utc_us)) {
        return false;
    }

    char observed_at[48];
    format_iso8601(utc_us, observed_at, sizeof(observed_at));

    char temp_part[96];
    if (e->data.temp_valid) {
        snprintf(temp_part, sizeof(temp_part),
                 "\"temperature\":%.2f,\"temperature_unit\":\"C\",\"temperature_status\":\"ok\"", e->data.temp_c);
    } else {
        snprintf(temp_part, sizeof(temp_part), "\"temperature_status\":\"fault\"");
    }

    char payload[PAYLOAD_MAX_LEN];
    int len = snprintf(payload, sizeof(payload),
        "{\"ts\":%llu,\"values\":{"
        "\"schema_version\":%d,\"event_id\":\"%s-%08lx-%lu\",\"device_id\":\"%s\","
        "\"observed_at\":\"%s\",\"source\":\"sensor\",\"seq\":%lu,%s,"
        "\"flow_rate\":%.2f,\"flow_unit\":\"L/min\",\"flow_hz\":%.1f,\"no_flow_s\":%lu,"
        "\"local_alarm\":%s,\"remote_alarm\":%s,\"power\":\"%s\"}}",
        (unsigned long long)(utc_us / 1000ull),
        SCHEMA_VERSION, DEVICE_ID, (unsigned long)boot_id, (unsigned long)e->seq, DEVICE_ID,
        observed_at, (unsigned long)e->seq, temp_part,
        e->data.flow_lpm, e->data.flow_hz, (unsigned long)e->data.no_flow_s,
        e->data.alarm ? "true" : "false", e->data.remote_alarm ? "true" : "false", e->data.power_on ? "on" : "off");
    if (len <= 0 || len >= (int)sizeof(payload)) {
        LOG("MQTT", "event #%lu dropped: payload too long", (unsigned long)e->seq);
        return true;
    }

    cyw43_arch_lwip_begin();
    err_t err = mqtt_publish(mqtt, TB_TELEMETRY_TOPIC, payload, (u16_t)len, MQTT_QOS, 0,
                             mqtt_publish_cb, (void *)(uintptr_t)e->seq);
    cyw43_arch_lwip_end();
    if (err != ERR_OK) {
        LOG("MQTT", "event #%lu not sent (err %d), will retry", (unsigned long)e->seq, err);
        return false;
    }
    LOG("MQTT", "event #%lu sent, observed_at %s, %d bytes", (unsigned long)e->seq, observed_at, len);
    return true;
}

static void cloud_task(void *pvParameters) {
    (void)pvParameters;

    if (cyw43_arch_init()) {
        LOG("WIFI", "FATAL: cyw43 Wi-Fi chip init failed, cloud disabled");
        vTaskDelete(NULL);
    }
    cyw43_arch_enable_sta_mode();
    mqtt = mqtt_client_new();
    if (mqtt == NULL) {
        LOG("MQTT", "FATAL: cannot allocate MQTT client, cloud disabled");
        vTaskDelete(NULL);
    }
    LOG("CLOUD", "boot_id %08lx, device_id %s", (unsigned long)boot_id, DEVICE_ID);

    bool sntp_started = false;
    bool sync_reported = false;
    bool has_pending = false;
    event_t pending;
    uint32_t reported_failed = 0;
    TickType_t next_mqtt_try = 0;

    for (;;) {
        if (!wifi_link_up()) {
            if (mqtt_connected) {
                LOG("WIFI", "link lost, MQTT offline, telemetry is buffered");
                mqtt_reset();
            }
            if (!wifi_connect()) {
                vTaskDelay(pdMS_TO_TICKS(RETRY_DELAY_MS));
                continue;
            }
        }

        if (!sntp_started) {
            sntp_start();
            sntp_started = true;
        }
        if (time_synced && !sync_reported) {
            uint64_t now_utc = 0;
            char iso[48];
            utc_from_mono(time_us_64(), &now_utc);
            format_iso8601(now_utc, iso, sizeof(iso));
            LOG("TIME", "UTC time synchronized: %s", iso);
            sync_reported = true;
        }

        if (mqtt_status_changed) {
            mqtt_status_changed = false;
            if (!mqtt_connected) {
                LOG("MQTT", "disconnected (status %d), reconnecting", (int)mqtt_last_status);
            }
        }
        if (!mqtt_connected && (int32_t)(xTaskGetTickCount() - next_mqtt_try) >= 0) {
            if (!mqtt_connect_broker()) {
                next_mqtt_try = xTaskGetTickCount() + pdMS_TO_TICKS(RETRY_DELAY_MS);
            }
        }

        while (mqtt_connected && time_synced) {
            if (!has_pending) {
                if (xQueueReceive(telemetry_queue, &pending, 0) != pdPASS) {
                    break;
                }
                has_pending = true;
            }
            if (!publish_event(&pending)) {
                break;
            }
            has_pending = false;
        }

        for (int i = 0; i < RPC_SLOTS; i++) {
            if (rpc_slots[i].ready) {
                if (mqtt_connected) {
                    handle_rpc(&rpc_slots[i]);
                }
                rpc_slots[i].ready = false;
            }
        }
        if (rpc_dropped != 0) {
            LOG("CMD", "%lu server commands dropped: too many at once", (unsigned long)rpc_dropped);
            rpc_dropped = 0;
        }

        if (pub_failed != reported_failed) {
            reported_failed = pub_failed;
            LOG("MQTT", "broker did not confirm event #%lu (QoS 1), %lu failed in total",
                (unsigned long)pub_failed_seq, (unsigned long)reported_failed);
        }

        vTaskDelay(pdMS_TO_TICKS(CLOUD_POLL_MS));
    }
}

/* ---------- Public API ---------- */

void cloud_submit(const telemetry_t *telemetry) {
    if (telemetry_queue == NULL) {
        return;
    }
    event_t e = { .seq = next_seq++, .data = *telemetry };
    if (xQueueSend(telemetry_queue, &e, 0) != pdPASS) {
        event_t dropped;
        if (xQueueReceive(telemetry_queue, &dropped, 0) == pdPASS) {
            LOG("CLOUD", "offline buffer full (%d events), oldest event #%lu dropped",
                TELEMETRY_QUEUE_LENGTH, (unsigned long)dropped.seq);
        }
        xQueueSend(telemetry_queue, &e, 0);
    }
}

void cloud_start(UBaseType_t priority, cloud_command_handler_t handler) {
    command_handler = handler;
    boot_id = get_rand_32();
    telemetry_queue = xQueueCreate(TELEMETRY_QUEUE_LENGTH, sizeof(event_t));
    if (telemetry_queue == NULL ||
        xTaskCreate(cloud_task, "cloud", CLOUD_TASK_STACK_SIZE, NULL, priority, NULL) != pdPASS) {
        LOG("CLOUD", "FATAL: cannot create cloud task");
    }
}
