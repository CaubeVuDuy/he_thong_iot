#pragma once
#include <stdint.h>

#define ESPNOW_MAGIC 0xA55A

enum EspNowMsgType : uint8_t {
  MSG_DISCOVER_REQ = 1,
  MSG_DISCOVER_ACK = 2,
  MSG_BELT_TELEMETRY = 3,
  MSG_BELT_HEALTH = 4,
  MSG_MASTER_CMD = 5,
  MSG_MASTER_ACK = 6
};

#pragma pack(push, 1)
typedef struct {
  uint16_t magic;
  uint8_t type;
  uint8_t channel;
  uint16_t seq;
  uint8_t is_fallen;
  uint8_t buzzer_on;
  float impact_g;
  float tilt_angle;
  float ai_score;
  char state_desc[24];
  char error_code[28];
  char detail[64];
} EspNowPacket;
#pragma pack(pop)
