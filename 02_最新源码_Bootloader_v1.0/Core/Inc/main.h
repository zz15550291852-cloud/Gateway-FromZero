#ifndef __MAIN_H
#define __MAIN_H

#ifdef __cplusplus
extern "C" {
#endif

#include "stm32f4xx_hal.h"

void Error_Handler(void);

#define LED0_Pin GPIO_PIN_5
#define LED0_GPIO_Port GPIOE
#define FLASH_CS_Pin GPIO_PIN_0
#define FLASH_CS_GPIO_Port GPIOB
#define W5500_CS_Pin GPIO_PIN_6
#define W5500_CS_GPIO_Port GPIOB
#define W5500_RST_Pin GPIO_PIN_7
#define W5500_RST_GPIO_Port GPIOB

#ifdef __cplusplus
}
#endif

#endif /* __MAIN_H */
