#include <stdio.h>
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
#define PAYLOAD_MAX_LEN         640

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
        return false;
    }
    mqtt_status_changed = false;
    if (!mqtt_connected) {
        LOG("MQTT", "connection refused, status %d (5 = wrong access token)", (int)mqtt_last_status);
        return false;
    }
    LOG("MQTT", "connected to ThingsBoard Cloud as %s", DEVICE_ID);
    return true;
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
        "\"local_alarm\":%s,\"power\":\"%s\"}}",
        (unsigned long long)(utc_us / 1000ull),
        SCHEMA_VERSION, DEVICE_ID, (unsigned long)boot_id, (unsigned long)e->seq, DEVICE_ID,
        observed_at, (unsigned long)e->seq, temp_part,
        e->data.flow_lpm, e->data.flow_hz, (unsigned long)e->data.no_flow_s,
        e->data.alarm ? "true" : "false", e->data.power_on ? "on" : "off");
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
                mqtt_connected = false;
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

void cloud_start(UBaseType_t priority) {
    boot_id = get_rand_32();
    telemetry_queue = xQueueCreate(TELEMETRY_QUEUE_LENGTH, sizeof(event_t));
    if (telemetry_queue == NULL ||
        xTaskCreate(cloud_task, "cloud", CLOUD_TASK_STACK_SIZE, NULL, priority, NULL) != pdPASS) {
        LOG("CLOUD", "FATAL: cannot create cloud task");
    }
}
