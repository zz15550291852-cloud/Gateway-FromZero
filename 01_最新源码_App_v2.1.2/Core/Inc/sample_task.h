#ifndef SAMPLE_TASK_H
#define SAMPLE_TASK_H

#include "rs485_modbus.h"

#define SAMPLE_PERIOD_MIN_MS  1000U
#define SAMPLE_PERIOD_MAX_MS 10000U
#define TEMP_THRESHOLD_MIN_X10 (-400)
#define TEMP_THRESHOLD_MAX_X10 800

typedef enum
{
    SAMPLE_RELAY_ON = 1U << 0,
    SAMPLE_RELAY_OFF = 1U << 1,
    SAMPLE_RELAY_AUTO = 1U << 2
} SampleRelayMode;

typedef struct
{
    int32_t on_x10;
    int32_t off_x10;
} RelayThresholds;

typedef struct
{
    SensorSample sample;
    int relay;
    uint32_t period_ms;
    RelayThresholds thresholds;
    uint8_t sampled;
    uint8_t manual;
} GatewayStatus;

uint8_t SampleTask_Init(void);
void SampleTask_Run(void);
GatewayStatus Sample_GetStatus(void);
uint8_t Sample_SetPeriod(uint32_t period_ms);
uint8_t Sample_SetThresholds(RelayThresholds thresholds);
uint8_t Sample_SetRelayMode(SampleRelayMode mode);

#endif
