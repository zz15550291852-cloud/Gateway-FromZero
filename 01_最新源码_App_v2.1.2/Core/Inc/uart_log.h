#ifndef UART_LOG_H
#define UART_LOG_H

#include "stm32f4xx_hal.h"

/* 获取串口互斥锁，发送一段日志，然后释放锁。 */
HAL_StatusTypeDef Log_Transmit(const uint8_t *data,
                               uint16_t length,
                               uint32_t timeout);

#endif