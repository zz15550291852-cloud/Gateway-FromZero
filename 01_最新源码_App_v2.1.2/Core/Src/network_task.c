/* 调度直连 TCP、MQTT、OTA 和 Flash，统一管理 SPI 总线使用顺序。 */
#include "network_task.h"
#include "gateway_config.h"
#include "soft_timer.h"
#include "main.h"
#include "cmsis_os.h"
#include "uart_log.h"
#include "flash_log.h"
#include "w5500.h"
#include "gateway_command.h"
#include "gateway_mqtt.h"
#include "gateway_ota.h"
#include "gateway_watchdog.h"
#include "gateway_diagnostics.h"
#include "gateway_sd.h"
#include <stdio.h>
#include <string.h>

#if GATEWAY_TCP_DEBUG_ENABLED
extern osMessageQueueId_t sampleQueueHandle;

typedef struct
{
    uint8_t text[sizeof("THRESH -400 -400")]; /* 最长命令加可选的回车 */
    uint8_t length;
} TcpCommand;

static uint8_t W5500_ReplyToCommand(const uint8_t *text, uint8_t length)
{
    if (length == 4 && memcmp(text, "PING", 4) == 0)
    {
        static const uint8_t pong[] = "PONG\r\n";
        return W5500_TCPSend(pong, sizeof(pong) - 1);
    }
    char reply[192];
    uint16_t size = ExecuteGatewayCommand(text, length, reply, sizeof(reply));
    return size == 0 || W5500_TCPSend((const uint8_t *)reply, size);
}

static uint8_t W5500_HandleCommands(TcpCommand *command)
{
    uint8_t bytes[32];
    uint16_t count;
    if (!W5500_TCPReadCommandBytes(bytes, &count))
    {
        return 0;
    }

    /* TCP 的一次读取可能只有半条命令，也可能包含多条命令。 */
    for (uint16_t i = 0; i < count; ++i)
    {
        if (bytes[i] == '\n')
        {
            uint8_t length = command->length;
            command->length = 0;
            if (length == 0 || length > sizeof(command->text))
            {
                continue;
            }
            if (command->text[length - 1] == '\r')
            {
                --length;
            }

            if (!W5500_ReplyToCommand(command->text, length))
            {
                return 0;
            }
        }
        else if (command->length < sizeof(command->text))
        {
            command->text[command->length++] = bytes[i];
        }
        else
        {
            command->length = sizeof(command->text) + 1; /* 忽略超长行直到换行 */
        }
    }
    return 1;
}

static void NetworkTask_ServiceTcp(uint8_t *tcp_connected, SoftTimer *tcp_retry_timer,
                                   TcpCommand *command)
{
    if (*tcp_connected)
    {
        if (!W5500_CheckConnection() || !W5500_HandleCommands(command))
        {
            *tcp_connected = 0;
            command->length = 0;
            W5500_TCPClose();
            SoftTimer_Start(tcp_retry_timer, HAL_GetTick(), 5000U);
        }
    }
    if (!*tcp_connected)
    {
        /* 上位机未启动时每5秒重试，避免连续连接等待拖慢 MQTT。 */
        if (SoftTimer_IsRunning(tcp_retry_timer, HAL_GetTick())) return;
        *tcp_connected = W5500_TCPConnect(5000);
        static const uint8_t connected[] = "TCP connected 192.168.10.100:5000\r\n";
        static const uint8_t retry[] = "TCP connect failed; sampling continues\r\n";
        if (*tcp_connected)
        {
            Log_Transmit(connected, sizeof(connected) - 1, 100);
        }
        else
        {
            Log_Transmit(retry, sizeof(retry) - 1, 100);
            SoftTimer_Start(tcp_retry_timer, HAL_GetTick(), 5000U);
            return;
        }
    }

    /* 仅在直连 TCP 已就绪时出队，避免未连接冷却期空耗掉采样记录。 */
    NetworkRecord record;
    osStatus_t queued = osMessageQueueGet(sampleQueueHandle, &record, NULL, 0U);
    if (queued == osErrorTimeout || queued == osErrorResource)
    {
        return;
    }
    if (queued != osOK)
    {
        Error_Handler();
    }

    char payload[224];
    int length = snprintf(payload, sizeof(payload),
        "seq=%lu age_ms=%lu queue_drop=%lu %s",
        (unsigned long)record.sequence,
        (unsigned long)(HAL_GetTick() - record.created_ms),
        (unsigned long)record.queue_dropped, record.text);
    if (length <= 0 || length >= (int)sizeof(payload))
    {
        Error_Handler();
    }
    if (!W5500_TCPSend((const uint8_t *)payload, (uint16_t)length))
    {
        *tcp_connected = 0;
        command->length = 0;
        W5500_TCPClose();
        SoftTimer_Start(tcp_retry_timer, HAL_GetTick(), 5000U);
        static const uint8_t failed[] = "TCP send failed; reconnect next sample\r\n";
        Log_Transmit(failed, sizeof(failed) - 1, 100);
    }
    else
    {
        FlashLog_RecordTcpSend();
    }
}
#endif

void NetworkTask_Run(void)
{
#if GATEWAY_TCP_DEBUG_ENABLED
    uint8_t tcp_connected = 0;
    SoftTimer tcp_retry_timer = {0};
    TcpCommand command = {0};
#endif
    uint8_t network_ready = 0;
    SoftTimer probe_retry_timer = {0};

    FlashLog_Init();
    GatewayOta_Init();

    for (;;)
    {
        /* 网络断开时，只要任务还在处理重试，就继续报告进度。 */
        Watchdog_ReportNetwork();
        FlashLog_Service();
        osDelay(FlashLog_IsBusy() ? 1U : 50U);
        uint32_t now = HAL_GetTick();
        if (!network_ready && !SoftTimer_IsRunning(&probe_retry_timer, now) &&
            !FlashLog_IsBusy())
        {
            network_ready = W5500_Probe();
            SoftTimer_Start(&probe_retry_timer, HAL_GetTick(), 2000U);
        }
        if (network_ready && !FlashLog_IsBusy())
        {
            MQTT_Service();
            GatewayOta_Service(network_ready);
        }
        GatewayOta_PollConfirm(network_ready);
        FlashLog_Pump();
        if (!FlashLog_IsBusy())
        {
            GatewaySd_PollFromNetTask();
        }
        GatewayDiagnostics_PollStacks();
        if (!FlashLog_IsBusy()) GatewayDiagnostics_PollNetwork(network_ready);
#if GATEWAY_TCP_DEBUG_ENABLED
        if (network_ready && !FlashLog_IsBusy())
        {
            NetworkTask_ServiceTcp(&tcp_connected, &tcp_retry_timer, &command);
        }
#endif
    }
}
