# water-cooling-monitor

Course project for "IoT Software", variant 26 "Water cooling", route B (physical device).

A Raspberry Pi Pico W measures coolant temperature (LM35) and flow (YF-S201) and publishes telemetry over MQTT to ThingsBoard Cloud. A ThingsBoard rule chain validates events, drops duplicates, stores history, evaluates the alarm rule and sends `alarm_on` / `alarm_off` to the Pico. The Pico switches the relay and buzzer and only then replies with an ACK.

## Alarm rule

- **Alarm:** T > 30.0 °C **and** no flow (< 0.67 L/min) for **more than** 10 s.
- **Clear:** T < 28.0 °C **or** flow restored.
- **Action:** the relay cuts equipment power, the buzzer beeps, the server raises a `Coolant failure` alarm.

The rule runs on the server (primary) and on the Pico (backup without network). Outputs are active while either alarm is active.

## Hardware

| Component | Pico W pin |
|---|---|
| LM35 module | V → VBUS (5 V), G → GND, S → GP26 / ADC0 |
| YF-S201 | red → 5 V, black → GND, yellow → 10 kΩ / 20 kΩ divider → GP14 |
| Buzzer | GP15 → 220 Ω → buzzer → GND |
| SRD-05VDC relay module | VCC → 5 V, GND → GND, IN → GP27 |

Do not connect 3V3 OUT (pin 36) to the 5 V rail.

![Wiring diagram](docs/wiring.png)

## Versions

Ubuntu 26.04.1 LTS, Pico SDK 2.3.1, Arm GNU Toolchain 14.2, picotool 2.3.1, CMake 4.2.3, FreeRTOS-Kernel V11.3.3 (submodule), ThingsBoard Cloud 4.4.2, mosquitto-clients 2.0.22, Python 3.

## Build and flash

```bash
git clone --recurse-submodules https://github.com/dariiats/water-cooling-monitor.git
cd water-cooling-monitor
cp include/secrets.example.h include/secrets.h    # fill in, see below
cmake -S . -B build -G Ninja
cmake --build build
picotool load -x build/water_cooling_monitor.uf2 -f   # or copy the .uf2 to RPI-RP2 in BOOTSEL mode
picocom -b 115200 /dev/ttyACM0                     # log; the firmware waits for the terminal
```

The Pico SDK, toolchain and picotool are easiest to install with the [Raspberry Pi Pico VS Code extension](https://github.com/raspberrypi/pico-vscode). Without it, set `PICO_SDK_PATH`.

`include/secrets.h` (git-ignored; the build stops if it is missing):

| Parameter | Value |
|---|---|
| `WIFI_SSID`, `WIFI_PASSWORD` | 2.4 GHz network |
| `TB_MQTT_HOST`, `TB_MQTT_PORT` | `mqtt.thingsboard.cloud`, `1883` |
| `TB_ACCESS_TOKEN` | device access token from ThingsBoard |
| `DEVICE_ID` | `water-cooling-01` (must match the device name) |

## ThingsBoard setup

1. Create a device `water-cooling-01` and copy its access token (**Manage credentials**).
2. Import `thingsboard/rule_chain_water_cooling.json` (Rule chains → Import).
3. In the Root Rule Chain, route **Post telemetry** to a rule chain node pointing at `Water cooling processing` (see `thingsboard/rule_chain_root.json`).
4. Import `thingsboard/dashboard_water_cooling.json` and select your device in the `Pico` alias and in widgets bound to the device directly.

Scripts are written in TBEL; JavaScript is not available in ThingsBoard Cloud.

## Expected log

```
[MQTT    ] connected to ThingsBoard Cloud as water-cooling-01
[MQTT    ] subscribed to server commands (v1/devices/me/rpc/request/+)
[MQTT    ] event #1 sent, observed_at 2026-12-13T10:00:02.004Z, ... bytes
```

Warm the LM35 above 30 °C with no flow for over 10 s:

```
[CMD     ] request 1: method=alarm_on command_id=cmd-... expires_at=...
[RELAY   ] equipment power OFF (relay released)
[CMD     ] ACK sent: cmd-... alarm_on -> applied
```

## Tests

`scenario/variant26.csv` holds 41 events with a 2 s step: normal → boundary (exactly 30.0 °C) → alarm → recovery, plus a sensor fault, a duplicate, a wrong-type value and a gap. Column `seq` is the event number, `expected` is the expected server reaction (`alarm_on` at event 27, `alarm_off` at event 32).

Switch the Pico off and make sure `srv_alarm = false`, then:

```bash
read -s TB_TOKEN; export TB_TOKEN
python3 scenario/replay.py              # real time, ~80 s; log in logs/scenario_<date>.log
python3 scenario/replay.py --dry-run    # print payloads only
```

Without the Pico both commands end in `unknown` (no ACK within 10 s). Foreign `device_id` and stale-timestamp checks are single `mosquitto_pub` events; the full T1–T11 matrix is in the project report.

## Message contract

| Topic | Direction | Content |
|---|---|---|
| `v1/devices/me/telemetry` | Pico → server | event: `schema_version`, `event_id` (`<device>-<boot_id>-<seq>`), `device_id`, `observed_at` (UTC), `source`, `seq`, `temperature`, `temperature_status`, `flow_rate`, units, `no_flow_s`, `local_alarm`, `remote_alarm`, `power` |
| `v1/devices/me/rpc/request/+` | server → Pico | `alarm_on` / `alarm_off` with `command_id`, `issued_at`, `expires_at` (+10 s) |
| `v1/devices/me/rpc/response/<id>` | Pico → server | ACK: `command_id`, `status` (`applied`, `expired`, `rejected`, `failed`), `ack_at`, `duplicate` |

The device is identified by its token, so `device_id` in the payload is checked against it. The server adds `received_at`.

## Storage

No separate database: ThingsBoard stores events and rejection/duplicate records as time series, rule state (`srv_*`), last accepted event (`last_*`) and command state (`cmd_*`) as server attributes, and alarms as `Coolant failure` alarms. REST API query examples with real responses are in [`docs/api_examples.txt`](docs/api_examples.txt).

## Limitations

- No TLS: MQTT on port 1883 is plain text.
- LM35 instead of the DS18B20 from the variant; sensors are not calibrated; flow is simulated by blowing through the sensor.
- The offline buffer holds 30 events (60 s); older events are dropped during longer outages.
- After a Pico restart the server does not resend the current command; the local rule restores the alarm within 10 s.
- The Pico remembers the last 8 commands, the server only the last one.
- The relay does not switch a real load.
