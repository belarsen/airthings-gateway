#pragma once
#include <stdint.h>

// Serial port (USB) speed for the log and the command line: 9600 8N1.
#define SERIAL_BAUD 9600

// ---------------------------------------------------------------------------
// Default Airthings sensors to read.
// These are only used until the sensor list is changed from the serial command
// line (AddSensor / DelSensor); after that the list stored in flash is used.
// Use the 10-digit serial number shown on the back of the device / in the app.
// The model is detected from the first four digits:
//   2930xxxxxx = Wave Plus, 2950xxxxxx = Wave Radon (Gen 2)
// Tip: every Airthings device the gateway hears is printed on the serial
// monitor at each scan, so you can also find the serial there.
// ---------------------------------------------------------------------------
static const uint32_t AIRTHINGS_SERIALS[] = {
    2950043963UL,   // Wave Radon (Gen 2)
    2930136115UL, // <- your Wave Plus serial goes here
};

// How often to read all sensors, in seconds. Each read wakes the device's
// radio, so very short intervals cost battery. Radon values only change about
// once an hour; temperature/humidity/CO2/VOC on the Wave Plus every 5 minutes.
#define POLL_INTERVAL_S   300

// How often to read the battery voltage, in seconds (default: once a day).
// It's also read on the first cycle after the gateway starts.
#define BATTERY_INTERVAL_S (24UL * 60UL * 60UL)

// How long each BLE scan runs, in milliseconds.
#define SCAN_TIME_MS      12000

// BLE connect timeout, in milliseconds.
#define CONNECT_TIMEOUT_MS 10000

// MQTT topics: <base>/<serial>/state and <base>/gateway/...
#define MQTT_BASE_TOPIC   "airthings"

// Publish Home Assistant MQTT discovery messages (1 = on, 0 = off).
#define HA_DISCOVERY        1
#define HA_DISCOVERY_PREFIX "homeassistant"

// Restart the ESP32 if Wi-Fi has been down this long (ms).
#define WIFI_WATCHDOG_MS  (5UL * 60UL * 1000UL)

// Restart the ESP32 after this many poll cycles in a row where no device
// could be read (recovers from a stuck BLE stack). 0 disables.
#define BLE_FAIL_RESTART_CYCLES 6
