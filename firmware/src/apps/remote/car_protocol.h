// ESP-NOW protocol between a remote (the Kidputer R/C app) and the ACEBOTT car.
// Shared verbatim by both firmwares: copy this file, never edit one copy alone.
// Bump CAR_PROTO_VERSION on any layout change.
#pragma once
#include <stdint.h>

#define CAR_PROTO_MAGIC 0x52414341u  // "ACAR" little-endian
#define CAR_PROTO_VERSION 1

enum CarMsgType : uint8_t {
  CAR_MSG_PING = 1,   // remote -> broadcast: "any car out there?" (also wakes a hopping car)
  CAR_MSG_HELLO = 2,  // car -> broadcast: name, owner, battery; sent after a PING and every second while owned
  CAR_MSG_DRIVE = 3,  // remote -> car: held controls, sent every 50 ms while the app is open
  CAR_MSG_HORN = 4,   // remote -> car: short beep
};

#pragma pack(push, 1)
struct CarMsgHeader {
  uint32_t magic;    // CAR_PROTO_MAGIC
  uint8_t version;   // CAR_PROTO_VERSION
  uint8_t type;      // CarMsgType
  uint16_t seq;      // sender's counter, for logs only
};

struct CarMsgPing {
  CarMsgHeader h;
  char remoteName[12];  // shown nowhere yet; for logs
};

struct CarMsgHello {
  CarMsgHeader h;
  char carName[16];
  uint8_t ownerMac[6];  // remote currently in control, all zero when free
  uint8_t channel;      // Wi-Fi channel the car listens on
  uint8_t obstacleCm;   // last ultrasonic reading, 255 = nothing in range
};

// Axes are -100..100. forward > 0 drives ahead, right > 0 strafes right,
// turn > 0 spins clockwise seen from above. speed is 0..100 (% of full PWM).
struct CarMsgDrive {
  CarMsgHeader h;
  uint8_t carMac[6];  // which car this is for (from its HELLO); all 0xFF = any free car
  int8_t forward;
  int8_t right;
  int8_t turn;
  uint8_t speed;
};

struct CarMsgHorn {
  CarMsgHeader h;
  uint8_t carMac[6];
  uint16_t ms;  // beep length, capped at 1000 by the car
};
#pragma pack(pop)

static_assert(sizeof(CarMsgHello) <= 250, "ESP-NOW payload limit");
