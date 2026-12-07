#pragma once
// Pure decoding helpers for Airthings BLE data. No Arduino dependencies,
// so this file can be unit-tested on a PC.

#include <math.h>
#include <stddef.h>
#include <stdint.h>

enum class WaveModel : uint8_t { Unknown, WavePlus, WaveRadonGen2 };

inline WaveModel modelFromSerial(uint32_t serial) {
    switch (serial / 1000000UL) {
        case 2930: return WaveModel::WavePlus;
        case 2950: return WaveModel::WaveRadonGen2;
        default:   return WaveModel::Unknown;
    }
}

inline const char *modelName(WaveModel m) {
    switch (m) {
        case WaveModel::WavePlus:      return "Wave Plus";
        case WaveModel::WaveRadonGen2: return "Wave Radon";
        default:                       return "Unknown";
    }
}

// GATT UUIDs (from Airthings' published read_waveplus.py / read_wave2.py)
static const char *const WAVE_PLUS_SERVICE_UUID = "b42e1c08-ade7-11e4-89d3-123b93f75cba";
static const char *const WAVE_PLUS_CHAR_UUID    = "b42e2a68-ade7-11e4-89d3-123b93f75cba";
static const char *const WAVE_GEN2_SERVICE_UUID = "b42e4a8e-ade7-11e4-89d3-123b93f75cba";
static const char *const WAVE_GEN2_CHAR_UUID    = "b42e4dcc-ade7-11e4-89d3-123b93f75cba";

// "Access control point" characteristics. Writing command 0x6d to one makes
// the device answer with a notification that includes the battery voltage.
// (Protocol as used by ESPHome / sverrham's sensor.airthings_wave.)
static const char *const WAVE_PLUS_ACP_UUID = "b42e2d06-ade7-11e4-89d3-123b93f75cba";
static const char *const WAVE_GEN2_ACP_UUID = "b42e50d8-ade7-11e4-89d3-123b93f75cba";
static const uint8_t     ACP_BATTERY_COMMAND = 0x6d;
// Response: 2-byte header (byte 0 = 0x6d), then a 28-byte block with the
// battery voltage in mV as uint16 LE at block offset 24 -> byte 26 overall.
static const size_t BATTERY_RESPONSE_LEN = 30;
static const size_t BATTERY_MV_OFFSET    = 26;

struct WaveReading {
    float temperature = NAN;   // °C
    float humidity    = NAN;   // %RH
    float pressure    = NAN;   // hPa        (Wave Plus only)
    int   radonShort  = -1;    // Bq/m³ 24 h average, -1 = not available yet
    int   radonLong   = -1;    // Bq/m³ long-term average
    int   co2         = -1;    // ppm        (Wave Plus only)
    int   voc         = -1;    // ppb        (Wave Plus only)
};

inline uint16_t le16(const uint8_t *p, size_t i) {
    return (uint16_t)(p[i] | (p[i + 1] << 8));
}

// Radon reads 0xFFFF-ish values during the first hour after power-up.
inline int radonOrMissing(uint16_t v) { return v <= 16383 ? (int)v : -1; }

// Layout for both models: <4B 8H little-endian, 20 bytes, byte 0 = version 1
//   B0 version, B1 humidity*2, B2 ambient light, B3 (unused)
//   H0 radon 24h, H1 radon long-term, H2 temperature*100,
//   H3 pressure*50, H4 CO2, H5 VOC  (H3..H5 only meaningful on Wave Plus)
inline bool decodeWave(WaveModel model, const uint8_t *p, size_t len, WaveReading &out) {
    if (p == nullptr || len < 20 || p[0] != 1) return false;
    if (model != WaveModel::WavePlus && model != WaveModel::WaveRadonGen2) return false;

    out = WaveReading();
    out.humidity    = p[1] / 2.0f;
    out.radonShort  = radonOrMissing(le16(p, 4));
    out.radonLong   = radonOrMissing(le16(p, 6));
    out.temperature = le16(p, 8) / 100.0f;

    if (model == WaveModel::WavePlus) {
        out.pressure = le16(p, 10) / 50.0f;
        uint16_t co2 = le16(p, 12);
        uint16_t voc = le16(p, 14);
        out.co2 = co2 < 0xFFFF ? (int)co2 : -1;
        out.voc = voc <= 16383 ? (int)voc : -1;
    }
    return true;
}

inline bool decodeBattery(const uint8_t *p, size_t len, float &volts) {
    if (p == nullptr || len < BATTERY_RESPONSE_LEN || p[0] != ACP_BATTERY_COMMAND) return false;
    uint16_t mv = le16(p, BATTERY_MV_OFFSET);
    if (mv < 1000 || mv > 4000) return false;  // 2x AA: sanity check
    volts = mv / 1000.0f;
    return true;
}

// Voltage -> percentage for 2x AA cells, piecewise linear. Same curve as the
// Airthings app (used by sensor.airthings_wave and Home Assistant).
inline int batteryPercent(float v) {
    struct Pt { float v; float pct; };
    static const Pt curve[] = {
        {2.10f, 0}, {2.20f, 5}, {2.50f, 28}, {2.60f, 53}, {2.80f, 81}, {3.00f, 100},
    };
    if (v <= curve[0].v) return 0;
    for (size_t i = 1; i < sizeof(curve) / sizeof(curve[0]); i++) {
        if (v <= curve[i].v) {
            const Pt &a = curve[i - 1], &b = curve[i];
            return (int)lroundf(a.pct + (v - a.v) * (b.pct - a.pct) / (b.v - a.v));
        }
    }
    return 100;
}

// Airthings advertises manufacturer data: company ID 0x0334 (little-endian),
// followed by the 32-bit serial number (little-endian).
inline bool serialFromManufacturerData(const uint8_t *p, size_t len, uint32_t &serial) {
    if (p == nullptr || len < 6 || p[0] != 0x34 || p[1] != 0x03) return false;
    serial = (uint32_t)p[2] | ((uint32_t)p[3] << 8) | ((uint32_t)p[4] << 16) | ((uint32_t)p[5] << 24);
    return true;
}
