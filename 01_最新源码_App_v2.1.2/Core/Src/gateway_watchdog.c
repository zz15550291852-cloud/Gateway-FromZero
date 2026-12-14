#include "gateway_watchdog.h"
#include "cmsis_os.h"
#include "main.h"

#define WATCHDOG_SAMPLE_FLAG  (1U << 0)
#define WATCHDOG_NETWORK_FLAG (1U << 1)
#define WATCHDOG_ALL_FLAGS    (WATCHDOG_SAMPLE_FLAG | WATCHDOG_NETWORK_FLAG)

static osThreadId_t watchdog_task;

static void Watchdog_Run(void *argument)
{
    IWDG_HandleTypeDef *iwdg = argument;

    for (;;)
    {
        /* 每次都等两边报告进度，两项标志在收取后自动清除。 */
        uint32_t flags = osThreadFlagsWait(WATCHDOG_ALL_FLAGS,
                                          osFlagsWaitAll, osWaitForever);

        if (flags != WATCHDOG_ALL_FLAGS || HAL_IWDG_Refresh(iwdg) != HAL_OK)
        {
            Error_Handler();
        }
    }
}

uint8_t Watchdog_Start(IWDG_HandleTypeDef *iwdg)
{
    static const osThreadAttr_t attributes = {
        .name = "watchdogTask",
        .stack_size = 512U,
        .priority = osPriorityNormal,
    };

    watchdog_task = osThreadNew(Watchdog_Run, iwdg, &attributes);
    return watchdog_task != NULL;
}

void Watchdog_ReportSample(void)
{
    osThreadFlagsSet(watchdog_task, WATCHDOG_SAMPLE_FLAG);
}

void Watchdog_ReportNetwork(void)
{
    osThreadFlagsSet(watchdog_task, WATCHDOG_NETWORK_FLAG);
}

uint32_t Watchdog_GetStackSpace(void)
{
    return osThreadGetStackSpace(watchdog_task);
}
