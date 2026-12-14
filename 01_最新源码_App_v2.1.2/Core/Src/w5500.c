/* SPI 寄存器访问、芯片探测及 W5500 TCP 收发。 */
#include "w5500.h"
#include "main.h"
#include "cmsis_os.h"
#include "uart_log.h"
#include "flash_log.h"
#include <stdio.h>
#include <string.h>

extern SPI_HandleTypeDef hspi1;

static uint8_t network_socket;

static void W5500_Reset(void)
{
    /* 暂时不选中芯片 */
    HAL_GPIO_WritePin(W5500_CS_GPIO_Port,
                      W5500_CS_Pin, GPIO_PIN_SET);

    /* 拉低复位脚 */
    HAL_GPIO_WritePin(W5500_RST_GPIO_Port,
                      W5500_RST_Pin, GPIO_PIN_RESET);
    osDelay(2);

    /* 释放复位，等待芯片启动 */
    HAL_GPIO_WritePin(W5500_RST_GPIO_Port,
                      W5500_RST_Pin, GPIO_PIN_SET);
    osDelay(200);
}

static HAL_StatusTypeDef W5500_Transfer(
    uint16_t address,
    uint8_t *data,
    uint16_t length,
    uint8_t write,
    uint8_t block)
{
    /* 报头和数据放在同一个全双工事务中，明确产生每个接收字节的时钟。 */
    uint8_t tx[35] = {0};
    uint8_t rx[35] = {0};
    if (data == NULL || length == 0 || length > 32 || block > 31)
    {
        return HAL_ERROR;
    }
    tx[0] = (uint8_t)(address >> 8);
    tx[1] = (uint8_t)address;
    /* 公共寄存器仍为块0，各 socket 的寄存器/TX/RX 块每组相差4。 */
    uint8_t selected_block = block;
    if (block >= 1 && block <= 3)
    {
        selected_block = (uint8_t)(block + network_socket * 4U);
    }
    tx[2] = (uint8_t)((selected_block << 3) | (write ? 0x04 : 0x00));
    for (uint16_t i = 0; i < length; ++i)
    {
        tx[3 + i] = write ? data[i] : 0xFF;
    }

    HAL_GPIO_WritePin(W5500_CS_GPIO_Port,
                      W5500_CS_Pin, GPIO_PIN_RESET);

    HAL_StatusTypeDef result = HAL_SPI_TransmitReceive(
        &hspi1, tx, rx, (uint16_t)(length + 3), 100);

    HAL_GPIO_WritePin(W5500_CS_GPIO_Port,
                      W5500_CS_Pin, GPIO_PIN_SET);

    if (result == HAL_OK && !write)
    {
        for (uint16_t i = 0; i < length; ++i)
        {
            data[i] = rx[3 + i];
        }
    }
    return result;
}

static HAL_StatusTypeDef W5500_CommonTransfer(
    uint16_t address, uint8_t *data, uint16_t length, uint8_t write)
{
    return W5500_Transfer(address, data, length, write, 0);
}

static HAL_StatusTypeDef W5500_ConfigNetwork(uint8_t reconnect)
{
    /*
     * 从公共寄存器0x0001开始连续排列：
     * 网关4字节、子网掩码4字节、
     * MAC地址6字节、IP地址4字节。
     */
    uint8_t config[18] = {
        0, 0, 0, 0,                     /* 直连实验，无网关 */
        255, 255, 255, 0,               /* 子网掩码 */
        0x02, 0x00, 0x00, 0x00, 0x00, 0x01, /* 实验MAC */
        192, 168, 10, 50                /* W5500的IP */
    };

    uint8_t readback[18] = {0};

    HAL_StatusTypeDef result = W5500_CommonTransfer(
        0x0001, readback, sizeof(readback), 0);

    if (result == HAL_OK && memcmp(config, readback, sizeof(config)) == 0)
    {
        return HAL_OK;
    }

    result = W5500_CommonTransfer(0x0001, config, sizeof(config), 1);

    if (result != HAL_OK)
    {
        return result;
    }

    result = W5500_CommonTransfer(
        0x0001, readback, sizeof(readback), 0);

    if (result != HAL_OK)
    {
        return result;
    }

    /* 逐字节检查，确认参数确实写进去了 */
    for (uint8_t i = 0; i < sizeof(config); ++i)
    {
        if (readback[i] != config[i])
        {
            return HAL_ERROR;
        }
    }

    if (reconnect)
    {
        static const uint8_t recovered[] = "W5500 network registers restored\r\n";
        Log_Transmit(recovered, sizeof(recovered) - 1, 100);
    }
    return HAL_OK;
}

static HAL_StatusTypeDef W5500_ReadVersion(uint8_t *version)
{
    uint8_t tx[4] = {0x00, 0x39, 0x00, 0xFF};
    uint8_t rx[4] = {0};

    /* 片选拉低，开始一次SPI通信 */
    HAL_GPIO_WritePin(W5500_CS_GPIO_Port,
                      W5500_CS_Pin, GPIO_PIN_RESET);

    HAL_StatusTypeDef result = HAL_SPI_TransmitReceive(
        &hspi1, tx, rx, sizeof(tx), 100);

    /* 无论成功还是失败，都释放片选 */
    HAL_GPIO_WritePin(W5500_CS_GPIO_Port,
                      W5500_CS_Pin, GPIO_PIN_SET);

    if (result == HAL_OK)
    {
        *version = rx[3];
    }

    return result;
}

/* 失败时测试 PB4 是否随内部上下拉变化，结束后恢复 Cube 配置。 */
static void W5500_DiagnoseMiso(void)
{
    GPIO_InitTypeDef miso = {
        .Pin = GPIO_PIN_4,
        .Mode = GPIO_MODE_AF_PP,
        .Speed = GPIO_SPEED_FREQ_VERY_HIGH,
        .Alternate = GPIO_AF5_SPI1
    };
    uint8_t pull_up_version = 0;
    uint8_t pull_down_version = 0;

    miso.Pull = GPIO_PULLUP;
    HAL_GPIO_Init(GPIOB, &miso);
    HAL_StatusTypeDef up_status = W5500_ReadVersion(&pull_up_version);

    miso.Pull = GPIO_PULLDOWN;
    HAL_GPIO_Init(GPIOB, &miso);
    HAL_StatusTypeDef down_status = W5500_ReadVersion(&pull_down_version);

    miso.Pull = GPIO_NOPULL;
    HAL_GPIO_Init(GPIOB, &miso);

    char message[96];
    int length = snprintf(message, sizeof(message),
        "W5500 MISO PB4 UP=%02X SPI=%u DOWN=%02X SPI=%u CS=%u RST=%u\r\n",
        (unsigned int)pull_up_version, (unsigned int)up_status,
        (unsigned int)pull_down_version, (unsigned int)down_status,
        (unsigned int)HAL_GPIO_ReadPin(W5500_CS_GPIO_Port, W5500_CS_Pin),
        (unsigned int)HAL_GPIO_ReadPin(W5500_RST_GPIO_Port, W5500_RST_Pin));
    if (length > 0 && length < (int)sizeof(message))
    {
        Log_Transmit((uint8_t *)message, (uint16_t)length, 100);
    }
}

/* 保存最近一次探测的五组结果，便于 ST-LINK 读取。每组依次为 Flash 和 W5500。 */
static volatile uint32_t spi_probe_results[5][2];

/* 启动时交替探测两个设备，再写入并读回网络参数。 */
uint8_t W5500_ReadLink(uint8_t *up)
{
    uint8_t phy;
    if (W5500_CommonTransfer(0x002E, &phy, 1, 0) != HAL_OK) return 0;
    *up = (phy & 0x01U) != 0U;
    return 1;
}

uint8_t W5500_Probe(void)
{
    char message[112];
    for (uint32_t i = 0; i < 5; ++i)
    {
        spi_probe_results[i][1] = 0;
    }
    W5500_Reset();

    for (uint32_t attempt = 1; attempt <= 5; ++attempt)
    {
        uint8_t flash_id[3];
        HAL_StatusTypeDef flash_status = Flash_ReadId(flash_id);

        uint8_t version = 0;
        HAL_StatusTypeDef status = W5500_ReadVersion(&version);
        spi_probe_results[attempt - 1][0] = ((uint32_t)flash_status << 24) |
            ((uint32_t)flash_id[0] << 16) | ((uint32_t)flash_id[1] << 8) | flash_id[2];
        spi_probe_results[attempt - 1][1] = 0x10000U | ((uint32_t)status << 8) | version;
        int length = snprintf(message, sizeof(message),
            "SPI try=%lu FLASH HAL=%u ID=%02X %02X %02X W5500 HAL=%u VERSION=0x%02X\r\n",
            (unsigned long)attempt, (unsigned int)flash_status,
            (unsigned int)flash_id[0], (unsigned int)flash_id[1],
            (unsigned int)flash_id[2], (unsigned int)status,
            (unsigned int)version);
        if (length > 0 && length < (int)sizeof(message))
        {
            Log_Transmit( (uint8_t *)message,
                              (uint16_t)length, 100);
        }

        if (attempt >= 2 && status == HAL_OK && version == 0x04)
        {
            HAL_StatusTypeDef network_status = W5500_ConfigNetwork(0);
            uint8_t phy = 0;
            HAL_StatusTypeDef phy_status = W5500_CommonTransfer(
                0x002E, &phy, 1, 0);
            length = snprintf(message, sizeof(message),
                "W5500 network=%s IP=192.168.10.50\r\n",
                network_status == HAL_OK ? "OK" : "FAIL");
            if (length > 0 && length < (int)sizeof(message))
            {
                Log_Transmit( (uint8_t *)message,
                                  (uint16_t)length, 100);
            }
            length = snprintf(message, sizeof(message),
                "W5500 link=%s PHY=0x%02X\r\n",
                phy_status != HAL_OK ? "READ_ERROR" :
                ((phy & 0x01U) != 0 ? "UP" : "DOWN"),
                (unsigned int)phy);
            if (length > 0 && length < (int)sizeof(message))
            {
                Log_Transmit( (uint8_t *)message,
                                  (uint16_t)length, 100);
            }
            return network_status == HAL_OK;
        }
        osDelay(50);
    }

    W5500_DiagnoseMiso();
    static const uint8_t failure[] = "W5500 probe FAILED\r\n";
    Log_Transmit( failure, sizeof(failure) - 1, 100);
    return 0;
}

static uint8_t W5500_Socket0Command(uint8_t command)
{
    if (W5500_Transfer(0x0001, &command, 1, 1, 1) != HAL_OK)
    {
        return 0;
    }
    uint32_t start = HAL_GetTick();
    do
    {
        uint8_t value = 0xFF;
        if (W5500_Transfer(0x0001, &value, 1, 0, 1) != HAL_OK)
        {
            return 0;
        }
        if (value == 0)
        {
            return 1;
        }
        osDelay(1);
    }
    while ((uint32_t)(HAL_GetTick() - start) < 100);
    return 0;
}

/* 当前选中的 socket 作为 TCP 客户端，连接电脑指定端口。 */
uint8_t W5500_TCPConnect(uint16_t destination_port)
{
    uint8_t mode = 0x01;
    uint8_t local_port[2] = {0x9C, (uint8_t)(0x40U + network_socket)};
    uint8_t server_ip[4] = {192, 168, 10, 100};
    uint8_t server_port[2] = {
        (uint8_t)(destination_port >> 8), (uint8_t)destination_port
    };
    uint8_t buffer_kb = 2; /* Socket0收发缓冲区各2KB */
    uint8_t state = 0;
    uint8_t phy = 0;

    /* 重连前先确认链路及本机 IP、MAC，避免用复位后的全零地址发出 ARP。 */
    if (W5500_CommonTransfer(0x002E, &phy, 1, 0) != HAL_OK || (phy & 1U) == 0U ||
        !W5500_Socket0Command(0x10) || /* CLOSE */
        W5500_ConfigNetwork(1) != HAL_OK)
    {
        return 0;
    }
    if (W5500_Transfer(0x001E, &buffer_kb, 1, 1, 1) != HAL_OK ||
        W5500_Transfer(0x001F, &buffer_kb, 1, 1, 1) != HAL_OK ||
        W5500_Transfer(0x0000, &mode, 1, 1, 1) != HAL_OK ||
        W5500_Transfer(0x0004, local_port, 2, 1, 1) != HAL_OK ||
        !W5500_Socket0Command(0x01)) /* OPEN */
    {
        return 0;
    }
    if (W5500_Transfer(0x0003, &state, 1, 0, 1) != HAL_OK)
    {
        return 0;
    }
    if (state != 0x13) /* SOCK_INIT */
    {
        return 0;
    }
    if (W5500_Transfer(0x000C, server_ip, 4, 1, 1) != HAL_OK ||
        W5500_Transfer(0x0010, server_port, 2, 1, 1) != HAL_OK ||
        !W5500_Socket0Command(0x04)) /* CONNECT */
    {
        return 0;
    }
    uint32_t start = HAL_GetTick();
    do
    {
        if (W5500_Transfer(0x0003, &state, 1, 0, 1) != HAL_OK)
        {
            return 0;
        }
            if (state == 0x17) /* SOCK_ESTABLISHED */
        {
            return 1;
        }
        if (state == 0x00)
        {
            return 0;
        }
        osDelay(10);
    }
    while ((uint32_t)(HAL_GetTick() - start) < 2000);
    W5500_Socket0Command(0x10);
    return 0;
}
/* Socket寄存器中的16位数采用高字节在前。 */
static uint8_t W5500_Socket0Read16(uint16_t address, uint16_t *value)
{
    uint8_t bytes[2];
    if (W5500_Transfer(address, bytes, 2, 0, 1) != HAL_OK)
    {
        return 0;
    }
    *value = (uint16_t)(((uint16_t)bytes[0] << 8) | bytes[1]);
    return 1;
}

static uint8_t W5500_Socket0Read16Stable(uint16_t address, uint16_t *value)
{
    uint16_t first = 0, second = 0;
    for (uint8_t attempt = 0; attempt < 4U; ++attempt)
    {
        if (!W5500_Socket0Read16(address, &first) ||
            !W5500_Socket0Read16(address, &second))
        {
            return 0;
        }
        if (first == second)
        {
            *value = first;
            return 1;
        }
    }
    return 0;
}

/* 网络任务写入发送缓冲区，等待发送完成。 */
static uint8_t W5500_TcpFailure(const char *stage, uint16_t first, uint16_t second)
{
    char message[72];
    int length = snprintf(message, sizeof(message), "W5500 TCP %s a=0x%04X b=0x%04X\r\n",
        stage, (unsigned int)first, (unsigned int)second);
    if (length > 0 && length < (int)sizeof(message))
        Log_Transmit((const uint8_t *)message, (uint16_t)length, 100);
    return 0;
}

uint8_t W5500_CheckConnection(void)
{
    uint8_t state = 0, confirmed = 0;
    if (W5500_Transfer(0x0003, &state, 1, 0, 1) == HAL_OK && state == 0x17)
    {
        return 1;
    }
    /* 一次异常读数先复核，再决定是否关闭连接。 */
    if (W5500_Transfer(0x0003, &confirmed, 1, 0, 1) == HAL_OK && confirmed == 0x17)
    {
        return 1;
    }
    return W5500_TcpFailure("socket-state", state, confirmed);
}

uint8_t W5500_TCPSend(const uint8_t *data, uint16_t length)
{
    if (data == NULL || length == 0 || length > 2048)
    {
        return 0;
    }

    uint32_t start = HAL_GetTick();
    uint16_t free1 = 0, free2 = 0;
    for (;;)
    {
        if (!W5500_CheckConnection())
        {
            return 0;
        }
        if (!W5500_Socket0Read16(0x0020, &free1) ||
            !W5500_Socket0Read16(0x0020, &free2))
        {
            return W5500_TcpFailure("send-space-read", free1, free2);
        }
        /* 空闲计数可能随ACK变化，连续两次一致再使用。 */
        if (free1 == free2 && free1 >= length)
        {
            break;
        }
        if ((uint32_t)(HAL_GetTick() - start) >= 500)
        {
            return W5500_TcpFailure("send-space", free1, free2);
        }
        osDelay(1);
    }

    uint16_t write_pointer, read_before;
    if (!W5500_Socket0Read16Stable(0x0024, &write_pointer) ||
        !W5500_Socket0Read16Stable(0x0022, &read_before))
    {
        return W5500_TcpFailure("send-read-pointers", 0, 0);
    }
    /* 上一次发送必须已完成，才可开始下一条消息。 */
    if (write_pointer != read_before)
    {
        return W5500_TcpFailure("send-pending", write_pointer, read_before);
    }
    uint16_t copied = 0;
    while (copied < length)
    {
        uint16_t offset = (uint16_t)((write_pointer + copied) & 0x07FFU);
        uint16_t chunk = (uint16_t)(length - copied);
        if (chunk > 32) chunk = 32;
        if (chunk > (uint16_t)(2048 - offset))
            chunk = (uint16_t)(2048 - offset);
        uint8_t bytes[32];
        for (uint16_t i = 0; i < chunk; ++i)
            bytes[i] = data[copied + i];
        /* block=2：Socket0的发送缓冲区；处理2KB边界回绕。 */
        if (W5500_Transfer(offset, bytes, chunk, 1, 2) != HAL_OK)
            return W5500_TcpFailure("send-write-buffer", offset, chunk);
        copied = (uint16_t)(copied + chunk);
    }

    write_pointer = (uint16_t)(write_pointer + length);
    uint8_t pointer_bytes[2] = {
        (uint8_t)(write_pointer >> 8), (uint8_t)write_pointer
    };
    uint8_t flags = 0x18; /* 写1清除旧的SEND_OK、TIMEOUT */
    if (W5500_Transfer(0x0024, pointer_bytes, 2, 1, 1) != HAL_OK ||
        W5500_Transfer(0x0002, &flags, 1, 1, 1) != HAL_OK ||
        !W5500_Socket0Command(0x20)) /* SEND */
        return W5500_TcpFailure("send-submit", write_pointer, length);

    start = HAL_GetTick();
    do
    {
        if (W5500_Transfer(0x0002, &flags, 1, 0, 1) != HAL_OK ||
            (flags & 0x08U) != 0)
            return W5500_TcpFailure("send-wait", flags, length);
        if (!W5500_CheckConnection()) return 0;
        if ((flags & 0x10U) != 0)
        {
            uint16_t read_after;
            if (!W5500_Socket0Read16(0x0022, &read_after))
                return W5500_TcpFailure("send-read-completion", 0, 0);
            uint16_t sent = (uint16_t)(read_after - read_before);
            flags = 0x10;
            if (W5500_Transfer(0x0002, &flags, 1, 1, 1) != HAL_OK)
                return W5500_TcpFailure("send-clear-completion", 0, 0);
            if (sent == length) return 1;
            /* 若一次SEND只完成部分数据，继续提交未完成部分，不重复复制。 */
            if (sent > length || !W5500_Socket0Command(0x20))
                return W5500_TcpFailure("send-progress", sent, length);
        }
        osDelay(1);
    }
    while ((uint32_t)(HAL_GetTick() - start) < 1500);
    return W5500_TcpFailure("send-timeout", flags, length);
}

static uint8_t W5500_TCPReadChunk(uint8_t bytes[32], uint16_t *count, uint8_t log_failure)
{
    uint16_t available, confirmed;
    *count = 0;
    if (!W5500_Socket0Read16(0x0026, &available) ||
        !W5500_Socket0Read16(0x0026, &confirmed))
    {
        return log_failure ? W5500_TcpFailure("recv-size", 0, 0) : 0;
    }
    if (available == 0 || available != confirmed)
    {
        return 1;
    }
    if (available > 2048U)
    {
        return log_failure ? W5500_TcpFailure("recv-size-range", available, 0) : 0;
    }

    uint16_t read_pointer;
    if (!W5500_Socket0Read16Stable(0x0028, &read_pointer))
    {
        return log_failure ? W5500_TcpFailure("recv-pointer", 0, 0) : 0;
    }

    /* 每轮只取一小段，跨过缓冲区末尾的部分留给下一轮。 */
    uint16_t offset = read_pointer & 0x07FFU;
    uint16_t chunk = available;
    if (chunk > 32U) chunk = 32U;
    if (chunk > 2048U - offset) chunk = (uint16_t)(2048U - offset);

    uint8_t buf1[32];
    uint8_t buf2[32];
    uint8_t matched = 0U;
    for (uint8_t attempt = 0; attempt < 4U; ++attempt)
    {
        if (W5500_Transfer(offset, buf1, chunk, 0, 3) != HAL_OK ||
            W5500_Transfer(offset, buf2, chunk, 0, 3) != HAL_OK)
        {
            return log_failure ? W5500_TcpFailure("recv-buffer", offset, chunk) : 0;
        }
        if (memcmp(buf1, buf2, chunk) == 0)
        {
            matched = 1U;
            break;
        }
    }
    if (!matched)
    {
        return log_failure ? W5500_TcpFailure("recv-verify", offset, chunk) : 0;
    }
    memcpy(bytes, buf1, chunk);

    /* 更新读指针并提交 RECV，通知 W5500 释放已读空间（W5500 需 RECV 后才锁存新指针）。 */
    read_pointer = (uint16_t)(read_pointer + chunk);
    uint8_t pointer_bytes[2] = {
        (uint8_t)(read_pointer >> 8), (uint8_t)read_pointer
    };
    if (W5500_Transfer(0x0028, pointer_bytes, 2, 1, 1) != HAL_OK ||
        !W5500_Socket0Command(0x40))
    {
        return log_failure ? W5500_TcpFailure("recv-commit", read_pointer, chunk) : 0;
    }

    *count = chunk;
    return 1;
}

uint8_t W5500_TCPReadBytes(uint8_t bytes[32], uint16_t *count)
{
    return W5500_TCPReadChunk(bytes, count, 0U);
}

void W5500_SelectSocket(uint8_t socket)
{
    network_socket = socket;
}

void W5500_TCPClose(void)
{
    W5500_Socket0Command(0x10);
}

uint8_t W5500_TCPReadCommandBytes(uint8_t bytes[32], uint16_t *received)
{
    return W5500_TCPReadChunk(bytes, received, 1U);
}
