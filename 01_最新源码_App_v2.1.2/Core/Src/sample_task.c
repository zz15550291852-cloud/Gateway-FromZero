/* 定时采集、回差温控，以及带请求编号队列的网络命令和采集任务交接。 */
#include "sample_task.h"
#include "gateway_config.h"
#include "main.h"
#include "cmsis_os.h"
#include "uart_log.h"
#include "flash_log.h"
#include "gateway_watchdog.h"
#include "gateway_rtc.h"
#include <stdio.h>
#include <string.h>

#if GATEWAY_TCP_DEBUG_ENABLED
extern osMessageQueueId_t sampleQueueHandle;
#endif

#define TEMP_RELAY_ON_X10        310  /* 默认吸合阈值31.0℃ */
#define TEMP_RELAY_OFF_X10       305  /* 默认断开阈值30.5℃ */
#define SAMPLE_PERIOD_DEFAULT_MS 2000U
#define SAMPLE_CMD_QUEUE_DEPTH   4U
#define SAMPLE_CMD_TIMEOUT_MS    3000U

#if TEMP_RELAY_OFF_X10 >= TEMP_RELAY_ON_X10
#error "Relay OFF threshold must be lower than ON threshold"
#endif

typedef enum
{
    SAMPLE_CMD_NONE = 0,
    SAMPLE_CMD_RELAY_ON,
    SAMPLE_CMD_RELAY_OFF,
    SAMPLE_CMD_RELAY_AUTO,
    SAMPLE_CMD_PERIOD,
    SAMPLE_CMD_THRESHOLDS
} SampleCmdType;

typedef struct
{
    uint32_t req_id;
    SampleCmdType type;
    union
    {
        uint32_t period_ms;
        RelayThresholds thresholds;
    } param;
} SampleCommandMsg;

typedef struct
{
    uint32_t req_id;
    uint8_t success;
} SampleReplyMsg;

static GatewayStatus latest_status = {
    .period_ms = SAMPLE_PERIOD_DEFAULT_MS,
    .thresholds = {TEMP_RELAY_ON_X10, TEMP_RELAY_OFF_X10}
};

static osMessageQueueId_t sample_cmd_queue;
static osMessageQueueId_t sample_reply_queue;
static osMutexId_t sample_cmd_mutex;
static uint32_t sample_next_req_id;

uint8_t SampleTask_Init(void)
{
    static const osMessageQueueAttr_t cmd_attr = {.name = "sampleCmdQ"};
    static const osMessageQueueAttr_t reply_attr = {.name = "sampleReplyQ"};
    static const osMutexAttr_t mutex_attr = {.name = "sampleCmdMtx"};

    sample_cmd_queue = osMessageQueueNew(SAMPLE_CMD_QUEUE_DEPTH, sizeof(SampleCommandMsg), &cmd_attr);
    sample_reply_queue = osMessageQueueNew(SAMPLE_CMD_QUEUE_DEPTH, sizeof(SampleReplyMsg), &reply_attr);
    sample_cmd_mutex = osMutexNew(&mutex_attr);

    return (sample_cmd_queue != NULL && sample_reply_queue != NULL && sample_cmd_mutex != NULL) ? 1U : 0U;
}

static uint8_t Sample_SendCommand(SampleCommandMsg *cmd)
{
    if (sample_cmd_queue == NULL || sample_reply_queue == NULL || sample_cmd_mutex == NULL)
    {
        return 0U;
    }
    if (osMutexAcquire(sample_cmd_mutex, SAMPLE_CMD_TIMEOUT_MS) != osOK)
    {
        return 0U;
    }

    SampleReplyMsg stale;
    while (osMessageQueueGet(sample_reply_queue, &stale, NULL, 0U) == osOK) {}

    if (++sample_next_req_id == 0U)
    {
        ++sample_next_req_id;
    }
    cmd->req_id = sample_next_req_id;

    uint8_t result = 0U;
    if (osMessageQueuePut(sample_cmd_queue, cmd, 0U, 200U) == osOK)
    {
        uint32_t start = osKernelGetTickCount();
        for (;;)
        {
            uint32_t elapsed = osKernelGetTickCount() - start;
            if (elapsed >= SAMPLE_CMD_TIMEOUT_MS)
            {
                break;
            }
            uint32_t wait_ms = SAMPLE_CMD_TIMEOUT_MS - elapsed;
            SampleReplyMsg reply;
            if (osMessageQueueGet(sample_reply_queue, &reply, NULL, wait_ms) != osOK)
            {
                break;
            }
            if (reply.req_id == cmd->req_id)
            {
                result = reply.success;
                break;
            }
            /* 丢弃前一次超时后迟到的旧 req_id 回执，严防误确认当前命令。 */
        }
    }

    (void)osMutexRelease(sample_cmd_mutex);
    return result;
}

GatewayStatus Sample_GetStatus(void)
{
    int32_t previous_lock = osKernelLock();
    GatewayStatus status = latest_status;
    osKernelRestoreLock(previous_lock);
    return status;
}

uint8_t Sample_SetPeriod(uint32_t period_ms)
{
    SampleCommandMsg cmd = {
        .type = SAMPLE_CMD_PERIOD,
        .param.period_ms = period_ms
    };
    return Sample_SendCommand(&cmd);
}

uint8_t Sample_SetThresholds(RelayThresholds thresholds)
{
    SampleCommandMsg cmd = {
        .type = SAMPLE_CMD_THRESHOLDS,
        .param.thresholds = thresholds
    };
    return Sample_SendCommand(&cmd);
}

uint8_t Sample_SetRelayMode(SampleRelayMode mode)
{
    SampleCommandMsg cmd = {0};
    switch (mode)
    {
        case SAMPLE_RELAY_ON:
            cmd.type = SAMPLE_CMD_RELAY_ON;
            break;
        case SAMPLE_RELAY_OFF:
            cmd.type = SAMPLE_CMD_RELAY_OFF;
            break;
        case SAMPLE_RELAY_AUTO:
            cmd.type = SAMPLE_CMD_RELAY_AUTO;
            break;
        default:
            return 0U;
    }
    return Sample_SendCommand(&cmd);
}

static void Sample_WaitForCommands(int *relay_confirmed, uint8_t *manual,
                                   uint32_t *period_ms, RelayThresholds *thresholds,
                                   uint32_t cycle_start)
{
    /* RTOS tick 为 1ms。对齐本轮采集起点，并在长周期时定期上报看门狗。 */
    uint32_t elapsed;
    while ((elapsed = osKernelGetTickCount() - cycle_start) < *period_ms)
    {
        uint32_t wait_ms = *period_ms - elapsed;
        if (wait_ms > 2000U)
        {
            wait_ms = 2000U;
        }
        SampleCommandMsg cmd;
        osStatus_t status = osMessageQueueGet(sample_cmd_queue, &cmd, NULL, wait_ms);
        if (status == osErrorTimeout)
        {
            Watchdog_ReportSample();
            continue;
        }
        if (status != osOK)
        {
            osDelay(wait_ms);
            Watchdog_ReportSample();
            continue;
        }

        uint8_t success = 0U;
        switch (cmd.type)
        {
            case SAMPLE_CMD_PERIOD:
                *period_ms = cmd.param.period_ms;
                success = 1U;
                break;
            case SAMPLE_CMD_THRESHOLDS:
                *thresholds = cmd.param.thresholds;
                success = 1U;
                break;
            case SAMPLE_CMD_RELAY_AUTO:
                *manual = 0U;
                success = 1U;
                break;
            case SAMPLE_CMD_RELAY_ON:
                *manual = 1U;
                success = Relay_Set(1U, 1U);
                *relay_confirmed = success ? 1 : -1;
                break;
            case SAMPLE_CMD_RELAY_OFF:
                *manual = 1U;
                success = Relay_Set(1U, 0U);
                *relay_confirmed = success ? 0 : -1;
                break;
            default:
                success = 0U;
                break;
        }

        int32_t previous_lock = osKernelLock();
        latest_status.relay = *relay_confirmed;
        latest_status.manual = *manual;
        latest_status.period_ms = *period_ms;
        latest_status.thresholds = *thresholds;
        osKernelRestoreLock(previous_lock);

        SampleReplyMsg reply = {
            .req_id = cmd.req_id,
            .success = success
        };
        (void)osMessageQueuePut(sample_reply_queue, &reply, 0U, 0U);
    }
}

void SampleTask_Run(void)
{
    char message[128];
    uint8_t relay_target = 0;
    uint8_t manual = 0;
    int relay_confirmed = -1;
    uint32_t period_ms = SAMPLE_PERIOD_DEFAULT_MS;
    RelayThresholds thresholds = {TEMP_RELAY_ON_X10, TEMP_RELAY_OFF_X10};
    uint32_t sequence = 0;
    uint32_t queue_dropped = 0;

    osDelay(1000);
    if (Relay_Set(1, 0)) relay_confirmed = 0;

    for (;;)
    {
        uint32_t cycle_start = osKernelGetTickCount();
        SensorSample sample = Sensor_Read();
        uint32_t sample_utc = 0U;
        uint8_t sample_tv = GatewayRtc_GetUtc(&sample_utc);
        uint32_t sample_created_ms = HAL_GetTick();
        int length;
        if (sample.valid)
        {
            if (sample.temperature_x10 >= thresholds.on_x10)
                relay_target = 1;
            else if (sample.temperature_x10 <= thresholds.off_x10)
                relay_target = 0;

            /* 回差区间保持原目标；只有状态变化或未知时才发命令。 */
            if (!manual && relay_confirmed != (int)relay_target)
            {
                uint8_t success = Relay_Set(1, relay_target);
                relay_confirmed = success ? (int)relay_target : -1;
                length = snprintf(message, sizeof(message),
                    "Relay target=%s reply=%s\r\n",
                    relay_target ? "ON" : "OFF", success ? "OK" : "FAIL");
                if (length > 0 && length < (int)sizeof(message))
                    Log_Transmit((uint8_t *)message, (uint16_t)length, 100);
            }
            length = snprintf(message, sizeof(message),
                "VALID hum_x10=%u temp_x10=%ld relay=%d\r\n",
                (unsigned int)sample.humidity_x10,
                (long)sample.temperature_x10, relay_confirmed);
        }
        else
        {
            uint8_t state;
            uint32_t uart_error;
            RS485_GetLastResult(&state, &uart_error);
            length = snprintf(message, sizeof(message),
                "Sensor read failed state=%u uart=0x%02lX\r\n",
                (unsigned int)state, (unsigned long)uart_error);
        }
        /* 将本轮采集和继电器状态作为一份快照交给网络任务查询。 */
        int32_t previous_lock = osKernelLock();
        latest_status = (GatewayStatus){
            .sample = sample, .relay = relay_confirmed, .period_ms = period_ms,
            .thresholds = thresholds, .sampled = 1, .manual = manual
        };
        osKernelRestoreLock(previous_lock);

        if (length > 0 && length < (int)sizeof(message))
        {
            Log_Transmit((uint8_t *)message, (uint16_t)length, 100);
            NetworkRecord record = {0};
            memcpy(record.text, message, (size_t)length + 1);
            record.sequence = ++sequence;
            record.created_ms = sample_created_ms;
            record.unix_time = sample_utc;
            record.temp_x10 = sample.valid ? (int16_t)sample.temperature_x10 : 0;
            record.hum_x10 = sample.valid ? (int16_t)sample.humidity_x10 : 0;
            record.relay = (int8_t)relay_confirmed;
            record.time_valid = sample_tv;
            record.quality = sample.valid ? 1U : 0U;
            record.reserved = 0U;
#if GATEWAY_TCP_DEBUG_ENABLED
            record.queue_dropped = queue_dropped;
            osStatus_t queued = osMessageQueuePut(sampleQueueHandle, &record, 0, 0);
            if (queued == osErrorResource)
            {
                NetworkRecord oldest;
                if (osMessageQueueGet(sampleQueueHandle, &oldest, NULL, 0) == osOK)
                {
                    ++queue_dropped;
                }
                record.queue_dropped = queue_dropped;
                queued = osMessageQueuePut(sampleQueueHandle, &record, 0, 0);
            }
            if (queued != osOK)
            {
                Error_Handler();
            }
#else
            (void)queue_dropped;
#endif
            FlashLog_QueueSample(&record);
        }
        /* 采集超时能正常结束该轮，同样算任务有进展。 */
        Watchdog_ReportSample();
        Sample_WaitForCommands(&relay_confirmed, &manual, &period_ms, &thresholds, cycle_start);
    }
}
