#ifndef RS485_MODBUS_H
#define RS485_MODBUS_H

#include <stdint.h>

typedef struct 
{
    uint8_t valid;//1:本次数据有效
    uint16_t humidity_x10;//湿度，单位0.1%RH
    int32_t temperature_x10;//温度，单位0.1℃
}SensorSample;

SensorSample Sensor_Read(void);
uint8_t Relay_Set(uint8_t channel, uint8_t on);
void RS485_GetLastResult(uint8_t *state, uint32_t *uart_error);

#endif
