#pragma once
#include <stdint.h>

// ESP-NOW message from sensor node -> gateway.
// Keep this file IDENTICAL in Final (sensor node) and Final2 (gateway).

constexpr uint8_t MSG_VERSION = 1;

constexpr uint8_t FLAG_TEMP_FAIL = 0x01;  // DS18B20 not found / read error
constexpr uint8_t FLAG_PH_FAIL   = 0x02;  // pH module gives no signal (unplugged?)
constexpr uint8_t FLAG_TURB_FAIL = 0x04;  // turbidity module gives no signal
constexpr uint8_t FLAG_TDS_FAIL  = 0x08;  // TDS module gives no signal

struct __attribute__((packed)) NodeReading {
  uint8_t  version;       // MSG_VERSION
  char     nodeId[8];     // e.g. "node1" (lets the gateway handle many nodes)
  uint32_t seq;           // increments every message -> packet loss metric
  uint32_t uptimeMs;
  float    ph;
  float    waterTempC;
  float    turbidityNtu;
  float    tdsPpm;
  float    phVolt;        // raw module voltages, used for calibration
  float    turbVolt;
  float    tdsVolt;
  uint8_t  flags;
};
