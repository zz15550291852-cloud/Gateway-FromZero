#ifndef GATEWAY_RECORD_H
#define GATEWAY_RECORD_H

#include <stdint.h>

typedef struct
{
    char text[128];
    uint32_t sequence;
    uint32_t created_ms;
    uint32_t queue_dropped;
    uint32_t unix_time;
    int16_t temp_x10;
    int16_t hum_x10;
    int8_t relay;
    uint8_t time_valid;
    uint8_t quality;
    uint8_t reserved;
} NetworkRecord;

_Static_assert(sizeof(NetworkRecord) == 152U, "NetworkRecord must be 152 bytes");

#endif
