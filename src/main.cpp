// Airthings Wave Plus / Wave Radon (Gen 2) -> MQTT gateway for ESP32 (Lolin32)
//
// Cycle (every POLL_INTERVAL_S):
//   1. BLE scan, match Airthings devices by the serial in their advertisement
//   2. connect to each configured sensor, read it, disconnect
//   3. publish JSON to airthings/<sensor>/state (retained)
//
// Topics (<mac> = this gateway's Wi-Fi MAC, 12 hex digits):
//   airthings/gateway/<mac>/status  "online" / "offline" (retained, MQTT Last Will)
//   airthings/gateway/<mac>/info    JSON: mac, ip, wifi rssi, uptime, free heap
//   airthings/<sensor>/state        JSON with the readings; <sensor> is the
//                                   sensor's name if set, otherwise its serial
//
// Serial CLI (9600 8N1 on the USB port), type "Help". Settings live in flash:
//   AddSensor <serial> / DelSensor <serial> / ListSensors
//   SetSensorName <serial|ble-mac> <name> / DelSensorName <serial|ble-mac> / ListSensorNames

#include <Arduino.h>
#include <ArduinoJson.h>
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <WiFi.h>

#include "airthings_decode.h"
#include "config.h"
#include "name_table.h"
#include "secrets.h"
#include "sensor_list.h"

#ifndef SERIAL_BAUD
#define SERIAL_BAUD 9600
#endif

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
static const char *const PREFS_NAMESPACE   = "airthings";
static const char *const PREFS_KEY_SENSORS = "sensors";
static const char *const PREFS_KEY_NAMES   = "snames";

struct Device {
    uint32_t      serial      = 0;
    WaveModel     model       = WaveModel::Unknown;
    String        name;                  // custom name, empty = use serial
    NimBLEAddress address;
    bool          seen         = false;  // found in the latest scan
    bool          addressKnown = false;  // found in at least one scan since boot
    int           rssi         = 0;
    uint8_t       failures     = 0;
    float         batteryV     = NAN;    // last known battery voltage
    uint32_t      batteryAtMs  = 0;      // millis() of last successful battery read
};

static std::vector<Device>           devices;      // managed with AddSensor/DelSensor
static std::vector<nametable::Entry> sensorNames;  // managed with Set/DelSensorName
static Preferences                   prefs;

static std::string ownMac;  // this gateway's Wi-Fi MAC, 12 lowercase hex digits
static String      statusTopic;
static String      infoTopic;

static WiFiClient   net;
static PubSubClient mqtt(net);

static uint32_t lastPoll        = 0;
static bool     pollNow         = true;  // at start-up and after CLI changes
static uint32_t wifiDownSince   = 0;
static uint32_t lastMqttAttempt = 0;
static uint8_t  failedCycles    = 0;

static String sensorId(const Device &d) {
    return d.name.length() ? d.name : String(d.serial);
}

static String stateTopic(const Device &d) {
    return String(MQTT_BASE_TOPIC "/") + sensorId(d) + "/state";
}

// ---------------------------------------------------------------------------
// Home Assistant discovery
// ---------------------------------------------------------------------------
struct SensorDef {
    const char *key;
    const char *name;
    const char *unit;
    const char *deviceClass;  // nullptr = none
    bool        wavePlusOnly;
    bool        diagnostic;
};

static const SensorDef SENSORS[] = {
    {"temperature",      "Temperature",       "°C",    "temperature",                      false, false},
    {"humidity",         "Humidity",          "%",     "humidity",                         false, false},
    {"radon_short_term", "Radon 24h average", "Bq/m³", nullptr,                            false, false},
    {"radon_long_term",  "Radon long-term",   "Bq/m³", nullptr,                            false, false},
    {"pressure",         "Pressure",          "hPa",   "atmospheric_pressure",             true,  false},
    {"co2",              "CO2",               "ppm",   "carbon_dioxide",                   true,  false},
    {"voc",              "VOC",               "ppb",   "volatile_organic_compounds_parts", true,  false},
    {"battery",          "Battery",           "%",     "battery",                          false, true},
    {"battery_voltage",  "Battery voltage",   "V",     "voltage",                          false, true},
    {"rssi",             "Bluetooth signal",  "dBm",   "signal_strength",                  false, true},
};

// Discovery topics and unique IDs use the serial, so renaming a sensor
// updates the existing Home Assistant device instead of creating a new one.
static void publishDiscoveryFor(const Device &d) {
#if HA_DISCOVERY
    if (d.model == WaveModel::Unknown) return;
    const String id = "airthings_" + String(d.serial);
    for (const SensorDef &s : SENSORS) {
        if (s.wavePlusOnly && d.model != WaveModel::WavePlus) continue;

        JsonDocument doc;
        doc["name"]         = s.name;
        doc["uniq_id"]      = id + "_" + s.key;
        doc["stat_t"]       = stateTopic(d);
        doc["val_tpl"]      = String("{{ value_json.") + s.key + " }}";
        doc["unit_of_meas"] = s.unit;
        if (s.deviceClass) doc["dev_cla"] = s.deviceClass;
        doc["stat_cla"]     = "measurement";
        doc["avty_t"]       = statusTopic;
        doc["exp_aft"]      = POLL_INTERVAL_S * 3;
        if (s.diagnostic) doc["ent_cat"] = "diagnostic";

        JsonObject dev = doc["dev"].to<JsonObject>();
        dev["ids"].add(id);
        dev["name"] = d.name.length() ? d.name
                                      : String("Airthings ") + modelName(d.model) + " " + String(d.serial);
        dev["mf"]   = "Airthings";
        dev["mdl"]  = modelName(d.model);
        dev["sn"]   = String(d.serial);

        String payload;
        serializeJson(doc, payload);
        String topic = String(HA_DISCOVERY_PREFIX "/sensor/") + id + "_" + s.key + "/config";
        if (!mqtt.publish(topic.c_str(), payload.c_str(), true)) {
            Serial.printf("[mqtt] discovery publish failed: %s\n", topic.c_str());
        }
    }
#endif
}

static void publishDiscovery() {
    for (const Device &d : devices) publishDiscoveryFor(d);
}

// ---------------------------------------------------------------------------
// Wi-Fi / MQTT
// ---------------------------------------------------------------------------
static void wifiWatchdog() {
    if (WiFi.status() == WL_CONNECTED) {
        wifiDownSince = 0;
        return;
    }
    if (wifiDownSince == 0) wifiDownSince = millis();
    if (millis() - wifiDownSince > WIFI_WATCHDOG_MS) {
        Serial.println("[wifi] down too long, restarting");
        ESP.restart();
    }
}

static bool ensureMqtt() {
    if (mqtt.connected()) return true;
    if (WiFi.status() != WL_CONNECTED) return false;
    if (millis() - lastMqttAttempt < 5000) return false;
    lastMqttAttempt = millis();

    String      clientId = String("airthings-gw-") + ownMac.c_str();
    const char *user     = strlen(MQTT_USER) ? MQTT_USER : nullptr;
    const char *pass     = strlen(MQTT_PASSWORD) ? MQTT_PASSWORD : nullptr;

    Serial.printf("[mqtt] connecting to %s:%d as %s\n", MQTT_HOST, MQTT_PORT, clientId.c_str());
    if (!mqtt.connect(clientId.c_str(), user, pass, statusTopic.c_str(), 1, true, "offline")) {
        Serial.printf("[mqtt] failed, state=%d\n", mqtt.state());
        return false;
    }
    Serial.println("[mqtt] connected");
    mqtt.publish(statusTopic.c_str(), "online", true);
    publishDiscovery();
    return true;
}

static void publishGatewayInfo() {
    JsonDocument doc;
    doc["mac"]       = String(nametable::formatMac(ownMac).c_str());
    doc["ip"]        = WiFi.localIP().toString();
    doc["wifi_rssi"] = WiFi.RSSI();
    doc["uptime_s"]  = millis() / 1000;
    doc["free_heap"] = ESP.getFreeHeap();
    JsonArray list = doc["sensors"].to<JsonArray>();
    for (const Device &d : devices) list.add(sensorId(d));
    String payload;
    serializeJson(doc, payload);
    mqtt.publish(infoTopic.c_str(), payload.c_str(), true);
}

// ---------------------------------------------------------------------------
// Settings in flash
// ---------------------------------------------------------------------------
static String readPref(const char *key, bool &exists) {
    String value;
    exists = false;
    if (prefs.begin(PREFS_NAMESPACE, true)) {
        exists = prefs.isKey(key);
        if (exists) value = prefs.getString(key, "");
        prefs.end();
    }
    return value;
}

static bool writePref(const char *key, const std::string &value) {
    if (!prefs.begin(PREFS_NAMESPACE, false)) return false;
    bool ok = prefs.putString(key, value.c_str()) == value.size() && prefs.isKey(key);
    prefs.end();
    return ok;
}

static Device makeDevice(uint32_t serial) {
    Device d;
    d.serial = serial;
    d.model  = modelFromSerial(serial);
    int n = nametable::findSerial(sensorNames, serial);
    if (n >= 0) d.name = sensorNames[n].name.c_str();
    return d;
}

// Until AddSensor/DelSensor is used for the first time, the list from
// config.h (AIRTHINGS_SERIALS) is used as the default.
static void loadSettings() {
    bool stored;
    sensorNames = nametable::parseTable(readPref(PREFS_KEY_NAMES, stored).c_str());

    String                raw = readPref(PREFS_KEY_SENSORS, stored);
    std::vector<uint32_t> list;
    if (stored) {
        list = sensorlist::parseList(raw.c_str());
    } else {
        for (uint32_t s : AIRTHINGS_SERIALS)
            if (list.size() < sensorlist::MAX_SENSORS) list.push_back(s);
    }
    devices.clear();
    for (uint32_t s : list) devices.push_back(makeDevice(s));

    Serial.printf("  sensors (%s):\n", stored ? "from flash" : "defaults from config.h");
    for (const Device &d : devices) {
        Serial.printf("    %lu  %-10s %s\n", (unsigned long)d.serial, modelName(d.model),
                      d.name.c_str());
    }
}

static bool saveSensors() {
    std::vector<uint32_t> list;
    for (const Device &d : devices) list.push_back(d.serial);
    return writePref(PREFS_KEY_SENSORS, sensorlist::serializeList(list));
}

static bool saveNames() {
    return writePref(PREFS_KEY_NAMES, nametable::serializeTable(sensorNames));
}

// ---------------------------------------------------------------------------
// BLE
// ---------------------------------------------------------------------------
static void scanForDevices() {
    for (Device &d : devices) d.seen = false;

    NimBLEScan *scan = NimBLEDevice::getScan();
    scan->setActiveScan(true);
    Serial.printf("[ble] scanning %u ms\n", (unsigned)SCAN_TIME_MS);
    NimBLEScanResults results = scan->getResults(SCAN_TIME_MS, false);

    for (int i = 0; i < results.getCount(); i++) {
        const NimBLEAdvertisedDevice *adv = results.getDevice(i);
        if (!adv || !adv->haveManufacturerData()) continue;

        std::string md = adv->getManufacturerData();
        uint32_t serial;
        if (!serialFromManufacturerData((const uint8_t *)md.data(), md.size(), serial)) continue;

        Serial.printf("[ble] Airthings %s serial=%lu addr=%s rssi=%d\n",
                      modelName(modelFromSerial(serial)), (unsigned long)serial,
                      adv->getAddress().toString().c_str(), adv->getRSSI());

        for (Device &d : devices) {
            if (d.serial == serial) {
                d.address      = adv->getAddress();
                d.rssi         = adv->getRSSI();
                d.seen         = true;
                d.addressKnown = true;
            }
        }
    }
    scan->clearResults();
}

// Battery: subscribe to the access control point, write 0x6d, wait for the
// notification with the voltage. Runs on an already-open connection.
static uint8_t         batteryBuf[64];
static volatile size_t batteryLen = 0;

static void onBatteryNotify(NimBLERemoteCharacteristic *, uint8_t *data, size_t len, bool) {
    size_t room = sizeof(batteryBuf) - batteryLen;
    size_t n    = len < room ? len : room;
    memcpy(batteryBuf + batteryLen, data, n);
    batteryLen += n;
}

// Diagnostic: print every characteristic of a service with its properties.
static void logCharacteristics(NimBLERemoteService *svc) {
    const std::vector<NimBLERemoteCharacteristic *> &chars = svc->getCharacteristics(true);
    for (NimBLERemoteCharacteristic *c : chars) {
        Serial.printf("    %s%s%s%s%s%s\n", c->getUUID().toString().c_str(),
                      c->canRead() ? " read" : "", c->canWrite() ? " write" : "",
                      c->canWriteNoResponse() ? " write-no-rsp" : "",
                      c->canNotify() ? " notify" : "", c->canIndicate() ? " indicate" : "");
    }
}

static bool readBattery(NimBLERemoteService *svc, Device &d) {
    const char *acpUuid = d.model == WaveModel::WavePlus ? WAVE_PLUS_ACP_UUID : WAVE_GEN2_ACP_UUID;
    NimBLERemoteCharacteristic *acp = svc->getCharacteristic(acpUuid);
    if (!acp) {
        Serial.printf("[ble] %lu: battery characteristic %s not found. Service has:\n",
                      (unsigned long)d.serial, acpUuid);
        logCharacteristics(svc);
        return false;
    }
    if (!acp->canNotify() && !acp->canIndicate()) {
        Serial.printf("[ble] %lu: battery characteristic can't notify/indicate:\n",
                      (unsigned long)d.serial);
        logCharacteristics(svc);
        return false;
    }

    batteryLen = 0;
    // Prefer notifications; fall back to indications if that's all it offers.
    if (!acp->subscribe(acp->canNotify(), onBatteryNotify)) {
        Serial.printf("[ble] %lu: battery subscribe failed\n", (unsigned long)d.serial);
        return false;
    }
    uint8_t cmd = ACP_BATTERY_COMMAND;
    bool    ok  = acp->writeValue(&cmd, 1, acp->canWrite());
    if (ok) {
        uint32_t start = millis();
        while (batteryLen < BATTERY_RESPONSE_LEN && millis() - start < 3000) delay(20);
    }
    acp->unsubscribe();

    float volts;
    if (!ok || !decodeBattery(batteryBuf, batteryLen, volts)) {
        Serial.printf("[ble] %lu: no valid battery response (%u bytes)\n",
                      (unsigned long)d.serial, (unsigned)batteryLen);
        return false;
    }
    d.batteryV    = volts;
    d.batteryAtMs = millis();
    Serial.printf("[ble] %lu: battery %.3f V (%d%%)\n", (unsigned long)d.serial, volts,
                  batteryPercent(volts));
    return true;
}

static bool batteryDue(const Device &d) {
    return isnan(d.batteryV) || millis() - d.batteryAtMs >= BATTERY_INTERVAL_S * 1000UL;
}

static bool readDevice(Device &d, WaveReading &out) {
    const bool  plus    = d.model == WaveModel::WavePlus;
    const char *svcUuid = plus ? WAVE_PLUS_SERVICE_UUID : WAVE_GEN2_SERVICE_UUID;
    const char *chrUuid = plus ? WAVE_PLUS_CHAR_UUID : WAVE_GEN2_CHAR_UUID;

    NimBLEClient *client = NimBLEDevice::createClient();
    if (!client) return false;
    client->setConnectTimeout(CONNECT_TIMEOUT_MS);

    bool ok = false;
    if (client->connect(d.address)) {
        NimBLERemoteService *svc = client->getService(svcUuid);
        NimBLERemoteCharacteristic *chr = svc ? svc->getCharacteristic(chrUuid) : nullptr;
        if (chr && chr->canRead()) {
            NimBLEAttValue v = chr->readValue();
            ok = decodeWave(d.model, v.data(), v.size(), out);
            if (!ok) Serial.printf("[ble] %lu: unexpected data (%u bytes)\n",
                                   (unsigned long)d.serial, (unsigned)v.size());
        } else {
            Serial.printf("[ble] %lu: service/characteristic not found\n", (unsigned long)d.serial);
        }
        // A failed battery read doesn't fail the whole cycle; it's retried next poll.
        if (ok && batteryDue(d)) readBattery(svc, d);
        client->disconnect();
    } else {
        Serial.printf("[ble] %lu: connect failed\n", (unsigned long)d.serial);
    }
    NimBLEDevice::deleteClient(client);
    return ok;
}

static void publishReading(const Device &d, const WaveReading &r) {
    JsonDocument doc;
    doc["serial"]      = d.serial;
    if (d.name.length()) doc["name"] = d.name;
    doc["model"]       = modelName(d.model);
    doc["gateway"]     = ownMac.c_str();
    doc["temperature"] = serialized(String(r.temperature, 2));
    doc["humidity"]    = serialized(String(r.humidity, 1));
    if (r.radonShort >= 0) doc["radon_short_term"] = r.radonShort;
    if (r.radonLong >= 0)  doc["radon_long_term"]  = r.radonLong;
    if (!isnan(r.pressure)) doc["pressure"] = serialized(String(r.pressure, 2));
    if (r.co2 >= 0) doc["co2"] = r.co2;
    if (r.voc >= 0) doc["voc"] = r.voc;
    if (!isnan(d.batteryV)) {
        doc["battery"]         = batteryPercent(d.batteryV);
        doc["battery_voltage"] = serialized(String(d.batteryV, 2));
    }
    doc["rssi"] = d.rssi;

    String payload;
    serializeJson(doc, payload);
    String topic = stateTopic(d);
    Serial.printf("[mqtt] %s %s\n", topic.c_str(), payload.c_str());
    mqtt.publish(topic.c_str(), payload.c_str(), true);
}

static void pollAll() {
    scanForDevices();
    mqtt.loop();

    bool anyOk = false;
    for (Device &d : devices) {
        if (d.model == WaveModel::Unknown) continue;
        if (!d.seen) {
            if (!d.addressKnown) {
                Serial.printf("[ble] %lu not seen in scan\n", (unsigned long)d.serial);
                continue;
            }
            // Advertisements are easy to miss at the edge of range; the
            // address doesn't change, so try connecting directly anyway.
            Serial.printf("[ble] %lu not seen in scan, trying last known address %s\n",
                          (unsigned long)d.serial, d.address.toString().c_str());
        }
        WaveReading r;
        bool ok = readDevice(d, r);
        if (!ok) {
            delay(1000);
            ok = readDevice(d, r);  // one retry
        }
        mqtt.loop();
        if (ok) {
            d.failures = 0;
            anyOk = true;
            if (ensureMqtt()) publishReading(d, r);
        } else {
            d.failures++;
        }
    }

    // Only count it as a failed cycle if there was something to read.
    if (!devices.empty()) failedCycles = anyOk ? 0 : failedCycles + 1;
#if BLE_FAIL_RESTART_CYCLES > 0
    if (failedCycles >= BLE_FAIL_RESTART_CYCLES) {
        Serial.println("[ble] no successful reads for too long, restarting");
        ESP.restart();
    }
#endif
    if (mqtt.connected()) publishGatewayInfo();
}

// ---------------------------------------------------------------------------
// Serial command line
// ---------------------------------------------------------------------------
static String cliLine;

static void cliPrompt() { Serial.print("> "); }

static int findDevice(uint32_t serial) {
    for (size_t i = 0; i < devices.size(); i++)
        if (devices[i].serial == serial) return (int)i;
    return -1;
}

// A sensor can be given by its serial, or by its Bluetooth MAC once it has
// been seen in a scan.
static bool resolveSensor(const std::string &arg, uint32_t &serial) {
    if (sensorlist::parseSerial(arg, serial)) return true;
    std::string mac;
    if (nametable::normalizeMac(arg, mac)) {
        for (const Device &d : devices) {
            std::string m;
            if (d.addressKnown && nametable::normalizeMac(d.address.toString(), m) && m == mac) {
                serial = d.serial;
                return true;
            }
        }
        Serial.println("Error: no sensor with that Bluetooth address has been seen yet. "
                       "Use the serial number instead.");
        return false;
    }
    Serial.println("Error: give a 10-digit serial number or a Bluetooth MAC address");
    return false;
}

// Apply a (possibly empty) name to a sensor on this gateway and move its topic.
static void applyName(Device &d, const String &newName) {
    if (d.name == newName) return;
    if (mqtt.connected()) mqtt.publish(stateTopic(d).c_str(), "", true);  // clear old retained
    d.name = newName;
    if (mqtt.connected()) publishDiscoveryFor(d);
    pollNow = true;  // publish on the new topic right away
}

static void cliHelp() {
    Serial.println("Commands (not case-sensitive):");
    Serial.println("  AddSensor <serial>                 read this sensor (10-digit serial)");
    Serial.println("  DelSensor <serial>                 stop reading this sensor");
    Serial.println("  ListSensors                        sensors on this gateway + last status");
    Serial.println("  SetSensorName <serial|mac> <name>  name a sensor (1-32 chars: A-Z a-z 0-9 - _)");
    Serial.println("  DelSensorName <serial|mac>         remove a sensor's name");
    Serial.println("  ListSensorNames                    all stored sensor names");
    Serial.println("  Help                               this text");
    Serial.println("<mac> is the sensor's Bluetooth address, e.g. 60:98:66:A7:22:1B (see ListSensors).");
    Serial.printf("This gateway: %s\n", nametable::formatMac(ownMac).c_str());
}

static void cliAddSensor(const std::vector<std::string> &args) {
    uint32_t serial;
    if (args.size() != 2 || !sensorlist::parseSerial(args[1], serial)) {
        Serial.println("Usage: AddSensor <10-digit serial>");
        return;
    }
    if (modelFromSerial(serial) == WaveModel::Unknown) {
        Serial.println("Error: unsupported model (serial must start with 2930 = Wave Plus "
                       "or 2950 = Wave Radon)");
        return;
    }
    if (findDevice(serial) >= 0) {
        Serial.printf("%lu is already in the list\n", (unsigned long)serial);
        return;
    }
    if (devices.size() >= sensorlist::MAX_SENSORS) {
        Serial.printf("Error: max %u sensors per gateway\n", (unsigned)sensorlist::MAX_SENSORS);
        return;
    }
    devices.push_back(makeDevice(serial));
    if (!saveSensors()) {
        devices.pop_back();
        Serial.println("Error: could not write to flash");
        return;
    }
    Serial.printf("OK: added %lu (%s), reading it now\n", (unsigned long)serial,
                  modelName(devices.back().model));
    if (mqtt.connected()) publishDiscoveryFor(devices.back());
    pollNow = true;
}

static void cliDelSensor(const std::vector<std::string> &args) {
    uint32_t serial;
    if (args.size() != 2 || !sensorlist::parseSerial(args[1], serial)) {
        Serial.println("Usage: DelSensor <10-digit serial>");
        return;
    }
    int i = findDevice(serial);
    if (i < 0) {
        Serial.printf("%lu is not in the list\n", (unsigned long)serial);
        return;
    }
    Device removed = devices[i];
    devices.erase(devices.begin() + i);
    if (!saveSensors()) {
        devices.insert(devices.begin() + i, removed);
        Serial.println("Error: could not write to flash");
        return;
    }
    // Home Assistant entities and the sensor's name are kept on purpose:
    // another gateway may take this sensor over. Delete the device in HA if
    // it's gone for good.
    Serial.printf("OK: removed %lu\n", (unsigned long)serial);
}

static void cliListSensors() {
    Serial.printf("Gateway %s\n", nametable::formatMac(ownMac).c_str());
    if (devices.empty()) {
        Serial.println("No sensors. Use AddSensor <serial>.");
        return;
    }
    Serial.printf("Sensors (%u/%u):\n", (unsigned)devices.size(), (unsigned)sensorlist::MAX_SENSORS);
    for (const Device &d : devices) {
        Serial.printf("  %lu  %-10s  %-16s ", (unsigned long)d.serial, modelName(d.model),
                      d.name.length() ? d.name.c_str() : "-");
        if (d.addressKnown)
            Serial.printf("%s  rssi %d dBm  ", d.address.toString().c_str(), d.rssi);
        else
            Serial.print("not found yet  ");
        if (!isnan(d.batteryV))
            Serial.printf("battery %.2f V (%d%%)  ", d.batteryV, batteryPercent(d.batteryV));
        if (d.failures) Serial.printf("failed reads in a row: %u", d.failures);
        Serial.println();
    }
}

static void cliSetSensorName(const std::vector<std::string> &args) {
    if (args.size() != 3) {
        Serial.println("Usage: SetSensorName <serial|mac> <name>");
        return;
    }
    uint32_t serial;
    if (!resolveSensor(args[1], serial)) return;
    const std::string &name = args[2];
    if (!nametable::validName(name)) {
        Serial.println("Error: name must be 1-32 characters: A-Z a-z 0-9 - _ (and not 'gateway')");
        return;
    }
    int other = nametable::findName(sensorNames, name);
    if (other >= 0 && sensorNames[other].serial != serial) {
        Serial.printf("Error: name '%s' is already used by %lu\n", name.c_str(),
                      (unsigned long)sensorNames[other].serial);
        return;
    }
    std::vector<nametable::Entry> backup = sensorNames;
    int i = nametable::findSerial(sensorNames, serial);
    if (i >= 0) {
        sensorNames[i].name = name;
    } else {
        if (sensorNames.size() >= nametable::MAX_ENTRIES) {
            Serial.println("Error: name table is full");
            return;
        }
        sensorNames.push_back({serial, name});
    }
    if (!saveNames()) {
        sensorNames = backup;
        Serial.println("Error: could not write to flash");
        return;
    }
    int d = findDevice(serial);
    Serial.printf("OK: %lu -> %s%s\n", (unsigned long)serial, name.c_str(),
                  d < 0 ? "  (not on this gateway's sensor list)" : "");
    if (d >= 0) {
        applyName(devices[d], String(name.c_str()));
        Serial.printf("    topic is now %s\n", stateTopic(devices[d]).c_str());
    }
}

static void cliDelSensorName(const std::vector<std::string> &args) {
    if (args.size() != 2) {
        Serial.println("Usage: DelSensorName <serial|mac>");
        return;
    }
    uint32_t serial;
    if (!resolveSensor(args[1], serial)) return;
    int i = nametable::findSerial(sensorNames, serial);
    if (i < 0) {
        Serial.printf("No name stored for %lu\n", (unsigned long)serial);
        return;
    }
    std::vector<nametable::Entry> backup = sensorNames;
    sensorNames.erase(sensorNames.begin() + i);
    if (!saveNames()) {
        sensorNames = backup;
        Serial.println("Error: could not write to flash");
        return;
    }
    Serial.printf("OK: name for %lu deleted\n", (unsigned long)serial);
    int d = findDevice(serial);
    if (d >= 0) {
        applyName(devices[d], String());
        Serial.printf("    topic is now %s\n", stateTopic(devices[d]).c_str());
    }
}

static void cliListSensorNames() {
    if (sensorNames.empty()) {
        Serial.println("No sensor names stored.");
        return;
    }
    Serial.printf("Sensor names (%u/%u):\n", (unsigned)sensorNames.size(),
                  (unsigned)nametable::MAX_ENTRIES);
    for (const nametable::Entry &e : sensorNames) {
        Serial.printf("  %lu  %-16s %s\n", (unsigned long)e.serial, e.name.c_str(),
                      findDevice(e.serial) < 0 ? "(not on this gateway)" : "");
    }
}

static void cliExecute(const String &line) {
    std::vector<std::string> args = nametable::tokenize(line.c_str());
    if (args.empty()) return;
    std::string cmd = nametable::lower(args[0]);
    if (cmd == "addsensor")             cliAddSensor(args);
    else if (cmd == "delsensor")        cliDelSensor(args);
    else if (cmd == "listsensors")      cliListSensors();
    else if (cmd == "setsensorname")    cliSetSensorName(args);
    else if (cmd == "delsensorname")    cliDelSensorName(args);
    else if (cmd == "listsensornames")  cliListSensorNames();
    else if (cmd == "help" || cmd == "?") cliHelp();
    else Serial.printf("Unknown command '%s'. Type Help.\n", args[0].c_str());
}

// Non-blocking: collects characters, echoes them, runs the line on Enter.
// Commands typed during a BLE poll (up to ~30 s) are handled right after it.
static void cliPoll() {
    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\r' || c == '\n') {
            if (cliLine.length()) {
                Serial.println();
                cliExecute(cliLine);
                cliLine = "";
                cliPrompt();
            } else if (c == '\r') {
                Serial.println();
                cliPrompt();
            }
        } else if (c == '\b' || c == 0x7f) {
            if (cliLine.length()) {
                cliLine.remove(cliLine.length() - 1);
                Serial.print("\b \b");
            }
        } else if (c >= 32 && c < 127 && cliLine.length() < 128) {
            cliLine += c;
            Serial.print(c);
        }
    }
}

// ---------------------------------------------------------------------------
void setup() {
    Serial.begin(SERIAL_BAUD);
    delay(200);
    Serial.println("\nAirthings MQTT gateway starting");

    // Wi-Fi must be in STA mode before its MAC can be read.
    // Note: do NOT call WiFi.setSleep(false) - modem sleep is required when
    // Wi-Fi and Bluetooth run together on the ESP32.
    WiFi.mode(WIFI_STA);
    uint8_t mac[6];
    WiFi.macAddress(mac);
    char macHex[13];
    snprintf(macHex, sizeof(macHex), "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    ownMac      = macHex;
    statusTopic = String(MQTT_BASE_TOPIC "/gateway/") + ownMac.c_str() + "/status";
    infoTopic   = String(MQTT_BASE_TOPIC "/gateway/") + ownMac.c_str() + "/info";
    Serial.printf("  gateway %s\n", nametable::formatMac(ownMac).c_str());

    loadSettings();

    WiFi.setAutoReconnect(true);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    mqtt.setServer(MQTT_HOST, MQTT_PORT);
    mqtt.setBufferSize(1024);  // discovery payloads are ~500 bytes
    mqtt.setKeepAlive(60);     // a scan + reads can block for ~30 s

    NimBLEDevice::init("");

    Serial.println("Type Help for commands.");
    cliPrompt();
}

void loop() {
    cliPoll();
    wifiWatchdog();
    ensureMqtt();
    mqtt.loop();

    // Only poll while MQTT is up, so we don't drain sensor batteries for nothing.
    if (mqtt.connected() &&
        (pollNow || millis() - lastPoll >= POLL_INTERVAL_S * 1000UL)) {
        pollNow  = false;
        lastPoll = millis();
        pollAll();
        cliPrompt();
    }
    delay(10);
}
