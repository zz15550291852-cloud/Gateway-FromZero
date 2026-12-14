#ifndef FLASH_LOG_H
#define FLASH_LOG_H

#include "gateway_record.h"
#include "stm32f4xx_hal.h"

typedef enum
{
    FLASH_LOG_READ_EMPTY,
    FLASH_LOG_READ_READY,
    FLASH_LOG_READ_FAILED
} FlashLogReadResult;

typedef enum
{
    FLASH_PUMP_IDLE = 0,
    FLASH_PUMP_STARTED,
    FLASH_PUMP_BACKOFF,
    FLASH_PUMP_QUEUE_EMPTY,
    FLASH_PUMP_NOT_READY
} FlashLogPumpStatus;

typedef enum
{
    FLASH_SD_PROBING = 0,
    FLASH_SD_ONLINE,
    FLASH_SD_OFFLINE
} FlashSdSyncState;

typedef struct
{
    NetworkRecord sample;
    uint32_t id;
    uint32_t cache_dropped;
    uint16_t slot;
    uint8_t recovered;
} FlashLogRecord;

/* 采集任务只负责入队，其他接口由网络任务调用。 */
void FlashLog_QueueSample(const NetworkRecord *record);
void FlashLog_Init(void);
void FlashLog_Service(void);
void FlashLog_Pump(void);
uint8_t FlashLog_IsBusy(void);
uint32_t FlashLog_GetPendingCount(void);
uint8_t FlashLog_Acknowledge(uint16_t slot);
FlashLogReadResult FlashLog_ReadOldest(FlashLogRecord *record);
void FlashLog_RecordTcpSend(void);
FlashLogPumpStatus FlashLog_GetLastPumpStatus(void);

/* SPI1 单任务独占的 SD 归档进度与扇区回收接口（仅 netTask 调用）。 */
void FlashLog_SetSdState(FlashSdSyncState state, uint32_t acked_id, uint8_t reset_watermark);
FlashLogReadResult FlashLog_ReadNextForSd(uint32_t after_id, FlashLogRecord *record);
uint32_t FlashLog_GetSdPendingCount(void);
uint32_t FlashLog_GetSdGapCount(void);
uint32_t FlashLog_GetSdAckedId(void);
uint32_t FlashLog_GetNewestId(void);
uint8_t FlashLog_IsHighWater(void);

/* 启动时对照探测共享 SPI 总线上的 Flash。 */
HAL_StatusTypeDef Flash_ReadId(uint8_t id[3]);

/* OTA 专用的外部 Flash 扩展区访问接口（仅 netTask 在 !FlashLog_IsBusy() 时调用，地址受 <1MB 保护）。 */
uint8_t FlashOta_EraseSector4K(uint32_t addr);
uint8_t FlashOta_WritePage(uint32_t addr, const uint8_t *data, uint16_t length);
uint8_t FlashOta_Read(uint32_t addr, uint8_t *data, uint32_t length);

#endif
