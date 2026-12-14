#ifndef GATEWAY_WATCHDOG_H
#define GATEWAY_WATCHDOG_H

#include "stm32f4xx_hal.h"

/* 在调度器启动前创建监控任务，IWDG 由 CubeIDE 生成的代码初始化。 */
uint8_t Watchdog_Start(IWDG_HandleTypeDef *iwdg);
void Watchdog_ReportSample(void);
void Watchdog_ReportNetwork(void);
uint32_t Watchdog_GetStackSpace(void);

#endif
