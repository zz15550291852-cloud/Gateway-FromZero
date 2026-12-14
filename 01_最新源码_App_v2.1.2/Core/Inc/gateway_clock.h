#ifndef GATEWAY_CLOCK_H
#define GATEWAY_CLOCK_H

#include <stdint.h>

/* 保持系统主频为 HSI 16 MHz 不变，独立开启 HSE 8 MHz -> PLL48CLK (48 MHz) 专供 SDIO。 */
uint8_t GatewayClock_InitSdio48MHz(void);
uint8_t GatewayClock_IsSdio48MHzReady(void);

#endif /* GATEWAY_CLOCK_H */
