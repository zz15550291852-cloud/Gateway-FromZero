#ifndef GATEWAY_DIAGNOSTICS_H
#define GATEWAY_DIAGNOSTICS_H

#include "stm32f4xx_hal.h"

typedef enum
{
    GATEWAY_LINK_UNKNOWN,
    GATEWAY_LINK_DOWN,
    GATEWAY_LINK_UP,
} GatewayLinkState;

typedef struct
{
    const char *reset_cause;
    const char *mqtt_fault;
    uint32_t flash_pending;
    uint32_t led_stack;
    uint32_t sample_stack;
    uint32_t network_stack;
    uint32_t watchdog_stack;
    uint32_t display_stack;
    uint32_t sd_stack;
    uint16_t boot_count;
    uint16_t iwdg_reset_count;
    GatewayLinkState link;
    uint8_t mqtt_online;
    uint8_t stack_ready;
} GatewayDiagnosticSnapshot;

/* 在调度器启动前打印并清除复位标志。 */
void GatewayDiagnostics_LogReset(UART_HandleTypeDef *uart);
/* 由网络任务定期调用，实际每 15 秒记录一次。 */
void GatewayDiagnostics_PollStacks(void);
/* 仅网络任务访问 W5500 和 Flash，并写入供 OLED 读取的状态副本。 */
void GatewayDiagnostics_PollNetwork(uint8_t w5500_ready);
/* reason 为静态字符串，NULL 保留上一次故障原因。 */
void GatewayDiagnostics_SetMqtt(uint8_t online, const char *reason);
GatewayDiagnosticSnapshot GatewayDiagnostics_GetSnapshot(void);

#endif
