#ifndef GATEWAY_DISPLAY_H
#define GATEWAY_DISPLAY_H

#include "stm32f4xx_hal.h"

/* 在调度器启动前创建 OLED 显示任务。 */
uint8_t GatewayDisplay_Start(I2C_HandleTypeDef *bus);
uint32_t GatewayDisplay_GetStackSpace(void);

#endif
