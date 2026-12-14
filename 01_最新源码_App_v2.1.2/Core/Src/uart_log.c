/* 通过 USART1 和互斥锁串行输出日志。 */
#include "uart_log.h"
#include "main.h"
#include "cmsis_os.h"

extern UART_HandleTypeDef huart1;
extern osMutexId_t uartMutexHandle;

HAL_StatusTypeDef Log_Transmit(const uint8_t *data,
                                    uint16_t length, uint32_t timeout)
{
    if (osMutexAcquire(uartMutexHandle, osWaitForever) != osOK)
    {
        return HAL_ERROR;
    }
    HAL_StatusTypeDef result = HAL_UART_Transmit(&huart1, data, length, timeout);
    if (osMutexRelease(uartMutexHandle) != osOK)
    {
        Error_Handler();
    }
    return result;
}
