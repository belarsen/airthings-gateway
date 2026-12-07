# Airthings BLE → MQTT gateway (ESP32 Lolin32)

Reads **Airthings Wave Plus** and **Wave Radon (Gen 2)** sensors over Bluetooth LE and publishes the readings to an MQTT broker. Several gateways can run side by side: each one identifies itself by its Wi-Fi MAC address, and the sensors each gateway reads are configured over the USB serial port, with no recompiling.

## Setup

1. Open this folder in VS Code with the PlatformIO extension.
2. Copy `include/secrets.example.h` to `include/secrets.h` and fill in your Wi-Fi and MQTT details.
3. Optional: put default sensor serials in `AIRTHINGS_SERIALS` in `include/config.h`. They're only used until you change the list from the command line.
4. **Close the Airthings app on your phone.** Each sensor accepts only one BLE connection at a time.
5. Build & upload, then open the Serial Monitor (9600 baud, 8N1).

The first few lines after a reset look garbled at 9600 baud. That's the ESP32 boot ROM, which always prints at 115200.

## Serial command line (9600 8N1)

Type `Help` for the list. Commands are not case-sensitive, and settings are stored in flash.

| Command | What it does |
|---|---|
| `AddSensor <serial>` | Read this sensor (10-digit serial; 2930… = Wave Plus, 2950… = Wave Radon). It's read right away. |
| `DelSensor <serial>` | Stop reading this sensor. |
| `ListSensors` | Sensors on this gateway with name, Bluetooth address, signal, battery and errors. |
| `SetSensorName <serial\|mac> <name>` | Give a sensor a name (1–32 chars: A–Z a–z 0–9 - _). The name is used in its MQTT topic and as its Home Assistant device name. |
| `DelSensorName <serial\|mac>` | Remove a sensor's name (its topic goes back to the serial). |
| `ListSensorNames` | All stored sensor names. |

`<mac>` is the sensor's Bluetooth address, as shown by `ListSensors`, e.g. `60:98:66:A7:22:1B`. It only works once the sensor has been seen in a scan; the serial always works.

Example:

```
> AddSensor 2950043963
OK: added 2950043963 (Wave Radon), reading it now
> SetSensorName 2950043963 basement
OK: 2950043963 -> basement
    topic is now airthings/basement/state
```

### Several gateways

Give each sensor to exactly one gateway (`AddSensor` on the gateway closest to it, `DelSensor` on the others). Two gateways reading the same sensor would fight over its single BLE connection.

Names are stored per gateway. If you move a sensor to another gateway, set its name there too.

## MQTT topics

| Topic | Content |
|---|---|
| `airthings/gateway/<gateway-mac>/status` | `online` / `offline` (retained, Last Will) |
| `airthings/gateway/<gateway-mac>/info` | `{"mac":…,"ip":…,"wifi_rssi":…,"uptime_s":…,"free_heap":…,"sensors":[…]}` |
| `airthings/<name or serial>/state` | readings as JSON (retained) |

`<gateway-mac>` is 12 lowercase hex digits, e.g. `a4cf12a4ae30`.

Example payloads:

```json
{"serial":2930136115,"name":"livingroom","model":"Wave Plus","gateway":"a4cf12a4ae30","temperature":21.50,"humidity":30.5,"radon_short_term":77,"radon_long_term":40,"pressure":1021.34,"co2":590,"voc":335,"battery":93,"battery_voltage":2.92,"rssi":-76}
{"serial":2950043963,"name":"basement","model":"Wave Radon","gateway":"a4cf12a4ae30","temperature":14.50,"humidity":46.0,"radon_short_term":136,"radon_long_term":145,"battery":91,"battery_voltage":2.90,"rssi":-76}
```

Units: °C, %RH, Bq/m³ (divide by 37 for pCi/L), hPa, ppm, ppb, % and V for the battery.
Radon keys are left out while the sensor is still warming up (the first hour after inserting batteries).

When a sensor is renamed, the retained message on its old topic is cleared.

The battery voltage is read on the first cycle after start-up and then once a day (`BATTERY_INTERVAL_S` in `config.h`). The percentage uses the same voltage curve as the Airthings app (2x AA: 3.0 V = 100 %, 2.1 V = 0 %).

## Home Assistant

MQTT discovery is on by default (`HA_DISCOVERY` in `config.h`). Each sensor shows up as a device. Its unique ID is based on the serial, so renaming a sensor updates the existing device instead of creating a new one. Each device is shown as unavailable when the gateway that reads it goes offline.

`DelSensor` doesn't remove the device from Home Assistant, because another gateway may be taking the sensor over. If a sensor is gone for good, delete the device in Home Assistant.

## Reliability features

- NimBLE stack (much smaller than Bluedroid, leaves room for Wi-Fi + MQTT)
- one retry per sensor per cycle; if a sensor is missed in a scan, the gateway connects to its last known address
- restarts the ESP32 if Wi-Fi is down for 5 minutes, or if no sensor can be read for 6 cycles in a row
- polling pauses while MQTT is disconnected, to save sensor battery

## Troubleshooting

- **`not seen in scan`**: the sensor is out of range or the phone app is connected to it. Move the ESP32 closer (RSSI better than about −90 dBm).
- **`connect failed`**: same causes; the retry usually recovers.
- **A command seems ignored**: during a poll (up to ~30 s) the gateway is busy with Bluetooth; the command runs as soon as the poll is done.
