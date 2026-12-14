#include "gateway_diagnostics.h"
#include "gateway_watchdog.h"
#include "gateway_display.h"
#include "gateway_rtc.h"
#include "gateway_sd.h"
#include "flash_log.h"
#include "w5500.h"
#include "uart_log.h"
#include "cmsis_os.h"
#include <stdio.h>

extern osThreadId_t ledTaskHandle;
extern osThreadId_t logTaskHandle;
extern osThreadId_t netTaskHandle;

static GatewayDiagnosticSnapshot snapshot = {
    .reset_cause = "Unknown",
};

static GatewayResetCode ResetCodeFromFlags(uint32_t flags)
{
    if (flags & RCC_CSR_IWDGRSTF) return GATEWAY_RST_IWDG;
    if (flags & RCC_CSR_WWDGRSTF) return GATEWAY_RST_WWDG;
    if (flags & RCC_CSR_SFTRSTF) return GATEWAY_RST_SOFT;
    if (flags & RCC_CSR_PORRSTF) return GATEWAY_RST_POR;
    if (flags & RCC_CSR_BORRSTF) return GATEWAY_RST_BOR;
    if (flags & RCC_CSR_LPWRRSTF) return GATEWAY_RST_LPWR;
    if (flags & RCC_CSR_PINRSTF) return GATEWAY_RST_PIN;
    return GATEWAY_RST_UNKNOWN;
}

static const char *ResetCauseName(GatewayResetCode code)
{
    switch (code)
    {
        case GATEWAY_RST_IWDG: return "IWDG";
        case GATEWAY_RST_WWDG: return "WWDG";
        case GATEWAY_RST_SOFT: return "Software";
        case GATEWAY_RST_POR:  return "PowerOn";
        case GATEWAY_RST_BOR:  return "Brownout";
        case GATEWAY_RST_LPWR: return "LowPower";
        case GATEWAY_RST_PIN:  return "Pin";
        default:               return "Unknown";
    }
}

void GatewayDiagnostics_LogReset(UART_HandleTypeDef *uart)
{
    const uint32_t flags = RCC->CSR;
    __HAL_RCC_CLEAR_RESET_FLAGS();
    GatewayResetCode code = ResetCodeFromFlags(flags);
    GatewayRtc_RecordReset(code);
    GatewayRtcStatus rtc = GatewayRtc_GetStatus();

    snapshot.reset_cause = ResetCauseName(code);
    snapshot.boot_count = rtc.boot_count;
    snapshot.iwdg_reset_count = rtc.iwdg_reset_count;

    const char *rtc_str = !rtc.lse_ready ? "LSE_FAIL" : (rtc.time_valid ? "OK" : "UNSYNC");
    char message[112];
    const int length = snprintf(message, sizeof(message),
        "Reset=%s CSR=0x%08lX boots=%u iwdg=%u rtc=%s\r\n",
        snapshot.reset_cause, (unsigned long)flags,
        (unsigned int)rtc.boot_count, (unsigned int)rtc.iwdg_reset_count, rtc_str);
    if (length > 0 && (size_t)length < sizeof(message))
    {
        /* 调度器尚未启动，此处直接使用串口发送。 */
        HAL_UART_Transmit(uart, (const uint8_t *)message, (uint16_t)length, 100U);
    }
}

void GatewayDiagnostics_PollStacks(void)
{
    static uint32_t last_report_ms;
    const uint32_t now = HAL_GetTick();
    if ((uint32_t)(now - last_report_ms) < 15000U) return;
    last_report_ms = now;

    /* CMSIS-RTOS2 返回自任务启动以来最小的剩余栈空间，单位是字节。 */
    const uint32_t led = osThreadGetStackSpace(ledTaskHandle);
    const uint32_t sample = osThreadGetStackSpace(logTaskHandle);
    const uint32_t watchdog = Watchdog_GetStackSpace();
    const uint32_t display = GatewayDisplay_GetStackSpace();
    const uint32_t sd = GatewaySd_GetStackSpace();
    char message[128];
    const uint32_t network = osThreadGetStackSpace(netTaskHandle);
    int32_t lock = osKernelLock();
    snapshot.led_stack = led;
    snapshot.sample_stack = sample;
    snapshot.network_stack = network;
    snapshot.watchdog_stack = watchdog;
    snapshot.display_stack = display;
    snapshot.sd_stack = sd;
    snapshot.stack_ready = 1U;
    osKernelRestoreLock(lock);
    const int length = snprintf(message, sizeof(message),
        "STACK min_free_bytes led=%lu sample=%lu network=%lu watchdog=%lu display=%lu sd=%lu\r\n",
        (unsigned long)led, (unsigned long)sample, (unsigned long)network,
        (unsigned long)watchdog, (unsigned long)display, (unsigned long)sd);
    if (length > 0 && (size_t)length < sizeof(message))
    {
        Log_Transmit((const uint8_t *)message, (uint16_t)length, 100U);
    }
}

void GatewayDiagnostics_PollNetwork(uint8_t w5500_ready)
{
    static uint32_t last_poll_ms;
    const uint32_t now = HAL_GetTick();
    if ((uint32_t)(now - last_poll_ms) < 1000U) return;
    last_poll_ms = now;

    GatewayLinkState link = GATEWAY_LINK_UNKNOWN;
    uint8_t up;
    if (w5500_ready && W5500_ReadLink(&up))
    {
        link = up ? GATEWAY_LINK_UP : GATEWAY_LINK_DOWN;
    }
    const uint32_t pending = FlashLog_GetPendingCount();

    int32_t lock = osKernelLock();
    snapshot.link = link;
    snapshot.flash_pending = pending;
    osKernelRestoreLock(lock);
}

void GatewayDiagnostics_SetMqtt(uint8_t online, const char *reason)
{
    int32_t lock = osKernelLock();
    snapshot.mqtt_online = online;
    if (reason != NULL) snapshot.mqtt_fault = reason;
    osKernelRestoreLock(lock);
}

GatewayDiagnosticSnapshot GatewayDiagnostics_GetSnapshot(void)
{
    int32_t lock = osKernelLock();
    GatewayDiagnosticSnapshot current = snapshot;
    osKernelRestoreLock(lock);
    return current;
}
