# water-cooling-monitor

Курсова робота з дисципліни «Програмне забезпечення інтернету речей», варіант 26 «Водяне охолодження», маршрут Б (фізичний пристрій).

Raspberry Pi Pico W вимірює температуру охолоджувальної рідини (LM35) і потік (YF-S201), передає телеметрію по MQTT у ThingsBoard Cloud. Обробник у ThingsBoard (Rule chain) перевіряє події, відкидає дублікати, зберігає історію, застосовує правило варіанта і надсилає на Pico команду `alarm_on` / `alarm_off`. Pico виконує команду (вимикає живлення реле, вмикає базер) і лише після цього відповідає ACK.

## Зміст

- [Правило варіанта](#правило-варіанта)
- [Архітектура](#архітектура)
- [Обладнання і підключення](#обладнання-і-підключення)
- [Версії і середовище](#версії-і-середовище)
- [Збирання і прошивка](#збирання-і-прошивка)
- [Налаштування ThingsBoard з нуля](#налаштування-thingsboard-з-нуля)
- [Перевірка роботи](#перевірка-роботи)
- [Сценарій на 41 подію](#сценарій-на-41-подію)
- [Тестові події](#тестові-події)
- [Контракт повідомлень](#контракт-повідомлень)
- [Сховище і запити](#сховище-і-запити)
- [Структура репозиторію](#структура-репозиторію)
- [Обмеження](#обмеження)

## Правило варіанта

| | Умова |
|---|---|
| Аварія | T > 30,0 °C **і** немає потоку (< 0,67 л/хв, тобто < 5 Гц) **понад** 10 с |
| Скасування | T < 28,0 °C **або** потік відновився |
| Дія при аварії | реле знеструмлює обладнання, базер пищить, на сервері створюється тривога `Coolant failure` (Critical) |

Рівно 30,0 °C або рівно 10 с без потоку аварію не вмикають. Гістерезис 2 °C захищає від «дребезгу» біля порогу.

Правило виконується у двох місцях: на сервері (основне, керує командами) і на Pico (резервне, працює без мережі). Реле і базер увімкнені, якщо активна хоча б одна з двох тривог. Серверна команда `alarm_off` не скасовує локальну аварію.

## Архітектура

```
LM35, YF-S201 ──> Pico W (FreeRTOS) ──MQTT QoS 1──> ThingsBoard Cloud
                     ^                                   │
                     │                       Root Rule Chain
                     │                                   v
                     │                    Water cooling processing:
                     │                    валідація → дублікати → збереження
                     │                    → правило → тривога → команда
                     │                                   │
                     └──── RPC alarm_on / alarm_off ─────┘
                     ───── ACK (applied / expired / rejected) ──> стан команди
                                                         │
                                                         v
                                                 Dashboard, REST API
```

Задачі FreeRTOS на Pico: `temp_task` (LM35, 1 с), `flow_task` (імпульси YF-S201, 1 с), `alarm_task` (локальне правило, виходи, телеметрія кожні 2 с), `cloud_task` (Wi-Fi, SNTP, MQTT, команди, буфер на 30 подій без зв'язку).

## Обладнання і підключення

| Компонент | Підключення до Pico W |
|---|---|
| Raspberry Pi Pico W | живлення по USB |
| LM35 (модуль) | V → 5 В (VBUS, пін 40), G → GND, S → GP26 / ADC0 (пін 31) |
| YF-S201 | червоний → 5 В, чорний → GND, жовтий → дільник 10 кОм / 2×10 кОм → GP14 (пін 19) |
| Базер | GP15 (пін 20) → 220 Ом → базер → GND |
| Модуль реле SRD-05VDC (high-level trigger) | VCC → 5 В, GND → GND, IN → GP27 (пін 32) |

Пін 36 (3V3 OUT) **не** підключати до шини 5 В. Обидві шини «+» макетної плати з'єднані перемичкою і мають 5 В від піна 40.

![Схема підключення](docs/wiring.png)

Реле працює за принципом fail-safe: у нормальному режимі воно ввімкнене (обладнання живиться), а під час аварії знеструмлюється. До контактів реле нічого небезпечного не підключено, стан видно за світлодіодом модуля.

## Версії і середовище

| Компонент | Версія |
|---|---|
| ОС розробки | Ubuntu 26.04.1 LTS |
| Pico SDK | 2.3.1 |
| Тулчейн | Arm GNU Toolchain 14.2 (`15_2_Rel1` у розширенні Pico VS Code) |
| picotool | 2.3.1 |
| CMake / Ninja | 4.2.3 / з розширення Pico VS Code |
| FreeRTOS-Kernel | V11.3.3 (git submodule у `lib/FreeRTOS-Kernel`) |
| ThingsBoard | Cloud 4.4.2 (PaaS), регіон North America (`mqtt.thingsboard.cloud`) |
| Mosquitto clients | `mosquitto_pub` для тестових подій |

## Збирання і прошивка

1. Клонувати репозиторій разом з FreeRTOS:

   ```bash
   git clone --recurse-submodules git@github.com:dariiats/water-cooling-monitor.git
   cd water-cooling-monitor
   ```

   Якщо репозиторій уже клоновано без submodule: `git submodule update --init`.

2. Встановити Pico SDK 2.3.1. Найпростіше через розширення [Raspberry Pi Pico для VS Code](https://github.com/raspberrypi/pico-vscode): воно саме завантажить SDK, тулчейн і picotool у `~/.pico-sdk`. Без розширення вкажіть шлях до SDK:

   ```bash
   export PICO_SDK_PATH=~/.pico-sdk/sdk/2.3.1
   ```

3. Створити файл із секретами (він у `.gitignore` і в репозиторій не потрапляє):

   ```bash
   cp include/secrets.example.h include/secrets.h
   ```

   Заповнити в `include/secrets.h`:

   | Параметр | Значення |
   |---|---|
   | `WIFI_SSID`, `WIFI_PASSWORD` | мережа Wi-Fi **2,4 ГГц** (5 ГГц Pico W не підтримує) |
   | `TB_MQTT_HOST`, `TB_MQTT_PORT` | `mqtt.thingsboard.cloud`, `1883` |
   | `TB_ACCESS_TOKEN` | токен пристрою з ThingsBoard (див. нижче) |
   | `DEVICE_ID` | `water-cooling-01`, має збігатися з назвою пристрою в ThingsBoard |

   Без `secrets.h` CMake зупиниться з підказкою, що робити.

4. Зібрати:

   ```bash
   cmake -S . -B build -G Ninja
   cmake --build build
   ```

   Результат: `build/water_cooling_monitor.uf2`.

5. Прошити. Або затиснути BOOTSEL, підключити Pico по USB і скопіювати `.uf2` на диск `RPI-RP2`, або:

   ```bash
   picotool load -x build/water_cooling_monitor.uf2 -f
   ```

6. Відкрити лог (USB CDC, 115200):

   ```bash
   picocom -b 115200 /dev/ttyACM0
   ```

   Прошивка чекає підключення терміналу, тому лог почнеться одразу з самоперевірки.

## Налаштування ThingsBoard з нуля

Потрібен будь-який акаунт ThingsBoard Cloud або власний ThingsBoard CE. Експортовані конфігурації лежать у `thingsboard/`.

1. **Пристрій.** Entities → Devices → «+» → назва `water-cooling-01`. Відкрити пристрій → **Manage credentials** → скопіювати Access token у `TB_ACCESS_TOKEN`.

2. **Обробник.** Rule chains → «+» → **Import rule chain** → `thingsboard/rule_chain_water_cooling.json` → зберегти.

3. **Root Rule Chain.** У ланцюжку Root вузол **Message Type Switch**, вихід **Post telemetry**, має вести у вузол **rule chain** `Water cooling processing`, а не у звичайний `Save Timeseries`. Інакше невалідні події теж зберігатимуться. Як зразок дивіться `thingsboard/rule_chain_root.json`. Його можна імпортувати й зробити кореневим (**Make root**), але після імпорту треба заново вибрати у вузлі `To water cooling processing` свій ланцюжок, бо ID у новому акаунті інші.

4. **Дашборд.** Dashboards → «+» → **Import dashboard** → `thingsboard/dashboard_water_cooling.json`. Після імпорту виберіть свій пристрій у **Aliases** → `Pico`, а також у джерелі даних віджетів `Coolant temperature`, `Coolant flow`, `No flow time` і `Alarms table`: експорт посилається на ID пристрою з початкового акаунта.

5. Вузли зі скриптами використовують мову **TBEL**. JavaScript у ThingsBoard Cloud недоступний.

### Що робить `Water cooling processing`

| Вузол | Роль |
|---|---|
| `Validate event` | перевіряє схему, типи, `device_id` = назва пристрою, префікс `event_id`, `seq`, `source`, діапазони (T −10…150 °C, потік 0…40 л/хв), одиниці, свіжість (не старше 10 хв, не з майбутнього понад 30 с); ставить `received_at` |
| `Rejection record` | невалідна подія не зберігається як телеметрія, записуються лише `rejected_event_id` і `rejected_reason` |
| `Load last event`, `Is new event?` | дедуплікація за `event_id` = `<device>-<boot_id>-<seq>`: нова, якщо змінився `boot_id` або `seq` більший за останній |
| `Duplicate record` | дублікат записується як `duplicate_event_id` і не запускає правило |
| `Save valid telemetry` | історія подій (time series) |
| `Evaluate`, `Save rule state` | автомат правила варіанта 26; стан у серверних атрибутах `srv_alarm`, `srv_temp_high`, `srv_no_flow_since`, `srv_no_flow_s`, тож він переживає перезапуск Pico |
| `Action?`, `Create/Clear coolant alarm` | тривога `Coolant failure` з причиною `reason` / `clear_reason` |
| `Build command` → … → `Send command to Pico` | команда зі станами `created → sent → applied` або `unknown` (немає ACK за 10 с); результат у атрибутах `cmd_*` |

## Перевірка роботи

Після старту в лозі Pico мають з'явитися такі рядки:

```
[SELFTEST] done: all checks passed
[WIFI    ] connected, IP 192.168.x.x
[TIME    ] UTC time synchronized: 2026-12-13T10:00:00.000Z
[MQTT    ] connected to ThingsBoard Cloud as water-cooling-01
[MQTT    ] subscribed to server commands (v1/devices/me/rpc/request/+)
[MQTT    ] event #1 sent, observed_at 2026-12-13T10:00:02.004Z, ... bytes
```

Повний цикл: нагріти LM35 понад 30 °C і не пропускати воду через датчик понад 10 с. Очікувано:

```
[CMD     ] request 1: method=alarm_on command_id=cmd-... expires_at=...
[CMD     ] server alarm ON
[RELAY   ] equipment power OFF (relay released)
[CMD     ] ACK sent: cmd-... alarm_on -> applied
```

На дашборді `srv_alarm = true`, у «Last command» `cmd_status = applied` з тим самим `cmd_id`, у таблиці тривог активна `Coolant failure`. Після відновлення потоку прийде `alarm_off`, тривога стане `Cleared`.

## Сценарій на 41 подію

`scenario/variant26.csv` задає відтворюваний часовий ряд з кроком 2 с: норма → межа → аварія → відновлення. `scenario/replay.py` надсилає його в ThingsBoard від імені пристрою з `source: "simulated"`. Потрібні лише Python 3 і `mosquitto_pub`.

| Секунди | Фаза | Що перевіряється | Очікувано |
|---|---|---|---|
| 0–18 | норма | потік є, T ≈ 25 °C; на 14-й секунді `temperature_status: fault` | дій немає |
| 20–34 | межа | T = 30,0 °C (не > 30) і немає потоку 14 с | аварії немає |
| 36–38 | потік повернувся | таймер відсутності потоку скидається | дій немає |
| 40–60 | аварія | T 31…35 °C без потоку; на 52-й секунді минає понад 10 с | **`alarm_on`** один раз |
| 54 | дублікат | повтор того самого `event_id` | `duplicate_event_id`, без команди |
| 56 | помилковий тип | `"temperature": "hot"` | `rejected_reason` |
| 58 | пропуск | подія не надсилається, `seq` перескакує | наступна подія приймається |
| 62–80 | відновлення | потік повернувся, T падає до 25,5 °C | **`alarm_off`** на 62-й секунді |

Перед запуском **вимкніть Pico**, інакше її телеметрія змішається з подіями сценарію. Якщо на сервері вже активна тривога (`srv_alarm = true`), перша подія сценарію її зніме, і в журналі з'явиться зайвий `alarm_off`.

```bash
read -s TB_TOKEN; export TB_TOKEN
python3 scenario/replay.py              # у реальному часі, близько 80 с
python3 scenario/replay.py --fast       # без пауз, час подій зсувається в минуле
python3 scenario/replay.py --dry-run    # лише показати payload, нічого не надсилати
```

Журнал запуску друкується в термінал і зберігається в `logs/scenario_<дата>.log`: зсув, `seq`, `event_id`, значення і очікувана реакція. Порівняйте його з тривогами та атрибутами `cmd_*` у ThingsBoard. Pico вимкнена, тож обидві команди закінчаться станом `unknown`. Цикл з ACK перевіряється наживо з Pico.

У режимі `--fast` час подій береться з поля `ts`, тому правило спрацьовує на тих самих подіях, а команди йдуть майже одночасно.

## Тестові події

Тести можна виконати без Pico, надсилаючи події з ПК від імені пристрою. Щоб токен не з'явився на екрані чи в історії команд:

```bash
read -s TB_TOKEN
```

Шаблон однієї події (`source: "simulated"`):

```bash
pub() { mosquitto_pub -q 1 -h mqtt.thingsboard.cloud -p 1883 -t v1/devices/me/telemetry -u "$TB_TOKEN" -m "$1"; }
ev() {  # ev <boot> <seq> <temperature> <flow_rate>
  echo "{\"schema_version\":1,\"event_id\":\"water-cooling-01-$1-$2\",\"device_id\":\"water-cooling-01\",\"source\":\"simulated\",\"seq\":$2,\"temperature\":$3,\"temperature_unit\":\"C\",\"temperature_status\":\"ok\",\"flow_rate\":$4,\"flow_unit\":\"L/min\",\"no_flow_s\":0,\"local_alarm\":false,\"power\":\"on\"}"
}
BOOT=sim$(date +%H%M%S)
```

| Перевірка | Команда | Очікувано |
|---|---|---|
| Аварія і `unknown` без Pico (T1, T7) | `for i in $(seq 1 8); do pub "$(ev $BOOT $i 35.0 0)"; sleep 2; done` | тривога створена, `cmd_status`: `created → sent → unknown` |
| Відновлення (T3) | `for i in $(seq 9 11); do pub "$(ev $BOOT $i 25.0 3.0)"; sleep 2; done` | тривога `Cleared`, `clear_reason: coolant flow restored` |
| Дублікат (T4) | `pub "$(ev $BOOT 11 25.0 3.0)"` (повтор останньої) | `duplicate_event_id`, телеметрія не змінилась |
| Помилковий тип (T5) | `pub "$(ev $BOOT 12 '"hot"' 3.0)"` | `rejected_reason: temperature is not a number` |
| Чужий пристрій (T6) | подія з `"device_id":"other-device"` | `rejected_reason: device_id ... does not match ...` |
| Застаріла подія (T9) | `OLD=$(( $(date +%s%3N) - 900000 )); pub "{\"ts\":$OLD,\"values\":$(ev $BOOT 13 25.0 3.0)}"` | `rejected_reason: event older than 10 min` |

Таблиця тестів T1–T10 з результатами та доказами наведена в пояснювальній записці.

## Контракт повідомлень

### Телеметрія: Pico → `v1/devices/me/telemetry`, QoS 1, кожні 2 с

```json
{"ts": 1797093358272, "values": {
  "schema_version": 1,
  "event_id": "water-cooling-01-2cd3f146-37",
  "device_id": "water-cooling-01",
  "observed_at": "2026-12-12T16:35:58.272Z",
  "source": "sensor",
  "seq": 37,
  "temperature": 24.08, "temperature_unit": "C", "temperature_status": "ok",
  "flow_rate": 0.0, "flow_unit": "L/min", "flow_hz": 0.0,
  "no_flow_s": 74,
  "local_alarm": false, "remote_alarm": false, "power": "on"
}}
```

| Поле | Зміст |
|---|---|
| `ts`, `observed_at` | час вимірювання в UTC (SNTP), мс і ISO 8601 |
| `event_id` | `<device_id>-<boot_id>-<seq>`; `boot_id` випадковий при кожному старті, ключ дедуплікації |
| `source` | `sensor` (Pico), `simulated` (тестові події) |
| `temperature_status` | `ok` або `fault`; при `fault` поля `temperature` немає, і правило її не враховує |
| `no_flow_s` | скільки секунд немає потоку за даними Pico |
| `local_alarm`, `remote_alarm` | аварія за локальним правилом / за командою сервера |
| `power` | стан живлення обладнання через реле: `on` / `off` |

Сервер додає `received_at`, тобто час приймання події.

Тема `v1/devices/me/...` однакова для всіх пристроїв. Пристрій визначається токеном доступу, тому `device_id` у тілі звіряється з назвою пристрою, визначеною за токеном.

### Команда: сервер → `v1/devices/me/rpc/request/<id>`

```json
{"method": "alarm_on", "params": {
  "command_id": "cmd-1797093206051", "action": "alarm_on",
  "device_id": "water-cooling-01",
  "issued_at": "2026-12-12T16:33:26.051Z", "expires_at": "2026-12-12T16:33:36.051Z"}}
```

### ACK: Pico → `v1/devices/me/rpc/response/<id>`

```json
{"command_id": "cmd-1797093206051", "device_id": "water-cooling-01", "action": "alarm_on",
 "status": "applied", "ack_at": "2026-12-12T16:33:26.413Z",
 "duplicate": false, "local_alarm": false, "reason": ""}
```

`status`: `applied` (виконано, ACK надсилається тільки після перемикання реле й базера), `expired` (минув `expires_at`), `rejected` (чужий `device_id`, невідомий метод, немає `command_id`), `failed`. Pico пам'ятає 8 останніх `command_id`: повтор не виконується вдруге, а повертає попередній результат з `duplicate: true`.

## Сховище і запити

Окремої бази даних немає. Дані зберігає ThingsBoard:

| Що | Де в ThingsBoard | Ключі |
|---|---|---|
| Історія подій | time series пристрою | `temperature`, `flow_rate`, `no_flow_s`, `event_id`, `seq`, `observed_at`, `received_at`, `source`, ... |
| Відхилені й дублікати | time series | `rejected_event_id`, `rejected_reason`, `duplicate_event_id` |
| Остання прийнята подія | server attributes | `last_boot_id`, `last_seq` |
| Стан правила | server attributes | `srv_alarm`, `srv_temp_high`, `srv_no_flow_since`, `srv_no_flow_s` |
| Стан команди | server attributes | `cmd_id`, `cmd_action`, `cmd_status`, `cmd_issued_at`, `cmd_expires_at`, `cmd_ack_at`, `cmd_duplicate`, `cmd_reason` |
| Аварії | alarms | тип `Coolant failure`, `details.reason`, `details.clear_reason` |

Запити через [REST API](https://thingsboard.io/docs/reference/rest-api/). Для них потрібен JWT-токен користувача, а не токен пристрою. Найпростіше взяти його в Profile → **Copy JWT token**. Скопійоване значення починається з `Bearer `, тому префікс треба прибрати:

```bash
read -s JWT; JWT=${JWT#Bearer }
```

Інший спосіб — отримати JWT за логіном і паролем:

```bash
read -s TB_USER; read -s TB_PASS
JWT=$(curl -s -X POST https://thingsboard.cloud/api/auth/login -H 'Content-Type: application/json' \
  -d "{\"username\":\"$TB_USER\",\"password\":\"$TB_PASS\"}" | python3 -c 'import json,sys;print(json.load(sys.stdin)["token"])')
DEV=<ID пристрою з адресного рядка сторінки пристрою>

# останній стан
curl -s -H "X-Authorization: Bearer $JWT" \
  "https://thingsboard.cloud/api/plugins/telemetry/DEVICE/$DEV/values/timeseries?keys=temperature,flow_rate,source,observed_at,received_at"

# історія за останню годину, до 30 подій
NOW=$(date +%s%3N)
curl -s -H "X-Authorization: Bearer $JWT" \
  "https://thingsboard.cloud/api/plugins/telemetry/DEVICE/$DEV/values/timeseries?keys=temperature,flow_rate&startTs=$((NOW-3600000))&endTs=$NOW&limit=30"

# стан правила і команди
curl -s -H "X-Authorization: Bearer $JWT" \
  "https://thingsboard.cloud/api/plugins/telemetry/DEVICE/$DEV/values/attributes/SERVER_SCOPE?keys=srv_alarm,srv_no_flow_s,cmd_id,cmd_status,cmd_ack_at"
```

Реальні відповіді на ці запити після прогону сценарію (останній стан, історія, стан правила і команди, відхилені й дублікати, тривоги, запит без токена → `401`) збережено в [`docs/api_examples.txt`](docs/api_examples.txt). Значення time series API повертає рядками (`"25.5"`), атрибути — у власних типах (`false`, `0`).

## Структура репозиторію

```
CMakeLists.txt                 збірка, перевірка наявності secrets.h
include/
  FreeRTOSConfig.h             налаштування FreeRTOS (RP2040, 1 ядро, heap 128 КБ)
  lwipopts.h                   lwIP: MQTT, SNTP, DNS, DHCP
  cloud.h                      інтерфейс хмарної частини
  log.h                        формат логу [час мс] [тег]
  secrets.example.h            шаблон секретів (secrets.h — у .gitignore)
src/
  main.c                       датчики, локальне правило, реле, базер, самоперевірка
  cloud.c                      Wi-Fi, SNTP, MQTT, телеметрія, буфер, команди й ACK
lib/FreeRTOS-Kernel/           submodule FreeRTOS V11.3.3
scenario/
  variant26.csv                сценарій: 42 рядки, норма → межа → аварія → відновлення
  replay.py                    відтворення сценарію в ThingsBoard через mosquitto_pub
thingsboard/                   експорт Rule chain і дашборда
docs/wiring.png                схема підключення
docs/api_examples.txt          приклади відповідей REST API
```

## Обмеження

- **Немає TLS.** MQTT іде на порт 1883 відкрито, тож токен пристрою і команди можна перехопити в мережі. Для експлуатації потрібні MQTTS (8883) з перевіркою сертифіката і окремі облікові дані для кожного пристрою.
- **LM35 замість DS18B20** з варіанта через проблеми з пайкою. LM35 аналоговий: точність ±0,5…1 °C, чутливий до шуму живлення. Прошивка усереднює 64 вибірки, глушить базер під час вимірювання і відкидає стрибки понад 3 °C/с.
- **Хмара ThingsBoard Cloud.** Для повторення потрібен власний акаунт (безкоштовний план) або локальний ThingsBoard CE; конфігурацію відтворюють імпортом із `thingsboard/`.
- **Потік вимірюється без води:** у демонстрації його імітують продуванням датчика. Калібрування YF-S201 (7,5 Гц = 1 л/хв) взято з документації, а не перевірено.
- **Серверний відлік відсутності потоку** (`srv_no_flow_s`) рахується від першої події без потоку і не скидається при перезапуску Pico, а `no_flow_s` на Pico починається з нуля після старту.
- **Стан `sent`** означає «передано RPC-вузлу». Доставку непостійного RPC ThingsBoard окремо не підтверджує, виконання підтверджує лише ACK від Pico.
- Pico пам'ятає лише 8 останніх `command_id` і втрачає їх після перезапуску.
- Буфер без зв'язку вміщує 30 подій (1 хв). Старіші події відкидаються, а події старші 10 хв сервер однаково відхилить.
- Реле не комутує реального навантаження; прототип не підключають до небезпечного обладнання.
