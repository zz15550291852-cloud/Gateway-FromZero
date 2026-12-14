/* USART2 半双工收发、Modbus RTU 校验和设备访问。 */
#include "rs485_modbus.h"
#include "main.h"
#include "cmsis_os.h"
#include "uart_log.h"
#include <stdio.h>

extern UART_HandleTypeDef huart2;

#define RS485_GAP_TICKS 50U

/* USART2接收缓冲区 */
static uint8_t rs485_rx[9];

/* 0：等待接收，1：接收完成，2：接收出错 */
static volatile uint8_t rs485_rx_state = 0;

/* 记录串口错误类型 */
static volatile uint32_t rs485_uart_error = 0;

static uint16_t Modbus_CRC16(const uint8_t *data, uint16_t length)
{
    uint16_t crc = 0xFFFF;

    for (uint16_t i = 0; i < length; ++i)
    {
        crc ^= data[i];

        for (uint8_t bit = 0; bit < 8; ++bit)
        {
            if ((crc & 0x0001) != 0)
            {
                crc = (crc >> 1) ^ 0xA001;
            }
            else
            {
                crc = crc >> 1;
            }
        }
    }

    return crc;
}

void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
{
    if (huart->Instance == USART2)
    {
        rs485_rx_state = 1;
    }
}

void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
{
    if (huart->Instance == USART2)
    {
        rs485_uart_error |= HAL_UART_GetError(huart);
        rs485_rx_state = 2;
    }
}

static uint16_t RS485_Exchange(uint8_t request[8],
                               uint16_t expected_length)
{
    if (expected_length == 0 ||
    expected_length > sizeof(rs485_rx))
    {
    return 0;
    }
    /* 为前6字节计算CRC，低字节先发送 */
    uint16_t crc = Modbus_CRC16(request, 6);
    request[6] = (uint8_t)crc;
    request[7] = (uint8_t)(crc >> 8);

    /* 停止上一次接收，切换为发送方向 */
    HAL_NVIC_DisableIRQ(USART2_IRQn);
    HAL_UART_AbortReceive(&huart2);

    HAL_GPIO_WritePin(RS485_DIR_GPIO_Port,
                      RS485_DIR_Pin, GPIO_PIN_SET);
    osDelay(2);

    __HAL_UART_CLEAR_OREFLAG(&huart2);

    HAL_StatusTypeDef tx = HAL_UART_Transmit(
        &huart2, request, 8, 100);

    /* 清理残留数据，准备本次接收 */
    __HAL_UART_CLEAR_OREFLAG(&huart2);
    HAL_NVIC_ClearPendingIRQ(USART2_IRQn);

    rs485_rx_state = 0;
    rs485_uart_error = 0;

    HAL_StatusTypeDef rx = HAL_ERROR;

    if (tx == HAL_OK)
    {
        rx = HAL_UART_Receive_IT(
    &huart2, rs485_rx, expected_length);
    }

    /* 先准备好中断接收，再打开模块的接收通道 */
    HAL_NVIC_EnableIRQ(USART2_IRQn);
    HAL_GPIO_WritePin(RS485_DIR_GPIO_Port,
                      RS485_DIR_Pin, GPIO_PIN_RESET);

    if (tx != HAL_OK || rx != HAL_OK)
    {
        rs485_rx_state = 2;
        return 0;
    }

    /* 等待接收完成或出错，最多等待300ms */
    uint32_t start_ms = HAL_GetTick();

    while (rs485_rx_state == 0 &&
           (uint32_t)(HAL_GetTick() - start_ms) < 300)
    {
        osDelay(1);
    }

    /* 暂停串口中断，保存已经收到的字节数 */
    HAL_NVIC_DisableIRQ(USART2_IRQn);

    uint16_t received =
    (uint16_t)(expected_length - huart2.RxXferCount);

    HAL_UART_AbortReceive(&huart2);
    __HAL_UART_CLEAR_OREFLAG(&huart2);
    HAL_NVIC_ClearPendingIRQ(USART2_IRQn);

    HAL_NVIC_EnableIRQ(USART2_IRQn);

    osDelay(RS485_GAP_TICKS);

    return received;
}

SensorSample Sensor_Read(void)
{
  SensorSample sample={0};

  uint8_t request[8] = {
    0x01, 0x03, 0x00, 0x00,
    0x00, 0x02, 0x00, 0x00
  };

  uint16_t received = RS485_Exchange(request, 9);

  /* 检查接收是否完整 */
    if (received != 9 ||
        rs485_rx_state != 1 ||
        rs485_uart_error != 0)
    {
        return sample;
    }

    /* 检查回复报头 */
    if (rs485_rx[0] != 0x01 ||
        rs485_rx[1] != 0x03 ||
        rs485_rx[2] != 0x04)
    {
        return sample;
    }

    /* 检查CRC */
    uint16_t calculated_crc = Modbus_CRC16(rs485_rx, 7);

    uint16_t received_crc =
        (uint16_t)((uint16_t)rs485_rx[7] |
                   ((uint16_t)rs485_rx[8] << 8));

    if (calculated_crc != received_crc)
    {
        return sample;
    }

    /* 校验全部通过，解析数据 */
    sample.humidity_x10 =
        (uint16_t)(((uint16_t)rs485_rx[3] << 8) |
                   rs485_rx[4]);

    uint16_t raw_temperature =
        (uint16_t)(((uint16_t)rs485_rx[5] << 8) |
                   rs485_rx[6]);

    sample.temperature_x10 = raw_temperature;

    if ((raw_temperature & 0x8000U) != 0)
    {
        sample.temperature_x10 -= 65536;
    }

    sample.valid = 1;

    return sample;
}

/* 仅在任务中打印；只输出本次实际收发的字节。 */
static void Debug_PrintHex(const char *label, const uint8_t *data,
                           uint16_t size)
{
    char text[80];
    int pos = snprintf(text, sizeof(text), "%s:", label);

    for (uint16_t i = 0; i < size && pos > 0 &&
         (size_t)pos + 6U < sizeof(text); ++i)
    {
        pos += snprintf(text + pos, sizeof(text) - (size_t)pos,
                        " %02X", (unsigned int)data[i]);
    }

    if (pos > 0 && (size_t)pos + 3U < sizeof(text))
    {
        pos += snprintf(text + pos, sizeof(text) - (size_t)pos, "\r\n");
        Log_Transmit( (uint8_t *)text, (uint16_t)pos, 100);
    }
}

uint8_t Relay_Set(uint8_t channel, uint8_t on)
{
    /* 这块板只有通道1和通道2 */
    if (channel < 1 || channel > 2)
    {
        return 0;
    }

    uint8_t request[8] = {
        0x02, 0x05, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00
    };

    request[3] = channel - 1;
    request[4] = on ? 0xFF : 0x00;

    uint16_t received = RS485_Exchange(request, 8);

    char debug[100];
    int n = snprintf(
        debug, sizeof(debug),
        "RLY channel=%u target=%s RX=%u state=%u uart=0x%02lX\r\n",
        (unsigned int)channel, on ? "ON" : "OFF",
        (unsigned int)received, (unsigned int)rs485_rx_state,
        (unsigned long)rs485_uart_error);

    if (n > 0 && n < (int)sizeof(debug))
    {
        Log_Transmit( (uint8_t *)debug, (uint16_t)n, 100);
    }

    Debug_PrintHex("RLY TX", request, 8);
    Debug_PrintHex("RLY RX", rs485_rx, received);
    if (received != 8 ||
        rs485_rx_state != 1 ||
        rs485_uart_error != 0)
    {
        return 0;
    }

    /*
     * 05功能码正常回复会原样返回整条请求。
     * request末尾的CRC已由RS485_Exchange填写。
     */
    for (uint8_t i = 0; i < 8; ++i)
    {
        if (rs485_rx[i] != request[i])
        {
            return 0;
        }
    }

    return 1;
}

void RS485_GetLastResult(uint8_t *state, uint32_t *uart_error)
{
    *state = rs485_rx_state;
    *uart_error = rs485_uart_error;
}
