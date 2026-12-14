/* W25Q16JV 循环日志、提交确认、掉电恢复与 OTA 槽安全访问。 */
#include "flash_log.h"
#include "soft_timer.h"
#include "ota_shared.h"
#include "main.h"
#include "cmsis_os.h"
#include "uart_log.h"
#include <stdio.h>
#include <string.h>
#include <stddef.h>

extern SPI_HandleTypeDef hspi1;

/* W25Q16JV 的最后 32 KiB 用于循环日志，每条记录占一个 256 字节页。 */
#define FLASH_LOG_BASE      0x1F8000U
#define FLASH_LOG_SLOTS     128U
#define FLASH_LOG_PAGE      256U
#define FLASH_LOG_SECTOR    16U
#define FLASH_LOG_CHUNK     32U
#define FLASH_LOG_MAGIC     0x32474F4CU
#define FLASH_LOG_ACK_SIZE  8U
#define FLASH_LOG_ACK_OFFSET (sizeof(FlashLogEntry) + 8U)
#define FLASH_LOG_QUEUE_CAPACITY 128U

typedef struct
{
    uint32_t magic;
    uint32_t id;
    NetworkRecord sample;
    uint32_t crc;
    uint32_t committed;
} FlashLogEntry;

_Static_assert(FLASH_LOG_ACK_OFFSET + FLASH_LOG_ACK_SIZE <= FLASH_LOG_PAGE,
               "Flash log entry and acknowledgement must fit in a page");

typedef enum
{
    FLASH_LOG_DISABLED,
    FLASH_LOG_READY,
    FLASH_LOG_ERASING,
    FLASH_LOG_PROGRAMMING,
    FLASH_LOG_COMMITTING,
    FLASH_LOG_ACKNOWLEDGING
} FlashLogState;

/* 仅由网络任务调用 Flash 和 W5500，片选之间不会交叉。 */
static FlashLogState flash_log_state;
static FlashLogEntry flash_log_pending;
static uint8_t flash_log_used[FLASH_LOG_SLOTS];
static uint32_t flash_log_pending_ids[FLASH_LOG_SLOTS];
static uint32_t flash_log_committed_ids[FLASH_LOG_SLOTS];
static FlashSdSyncState flash_sd_state = FLASH_SD_PROBING;
static uint32_t flash_sd_probe_start_ms;
static uint32_t flash_sd_acked_id;
static uint32_t flash_sd_gap_count;
static uint32_t flash_sd_pending_erase_gap;
static uint16_t flash_log_ack_slot;
static uint32_t flash_log_ack_marker[2];
static uint16_t flash_log_slot;
static uint16_t flash_log_offset;
static uint8_t flash_log_bad_pages;
static uint8_t flash_log_erase_attempts;
static uint16_t flash_log_newest_slot = FLASH_LOG_SLOTS;
static SoftTimer flash_log_op_timer;
static SoftTimer flash_log_erase_wait_timer;
static SoftTimer flash_log_append_retry_timer;
static FlashLogPumpStatus flash_log_last_pump_status = FLASH_PUMP_IDLE;
/* 0..10 为写入诊断，11..15 为待发数、本次确认数、恢复待发数、最近确认ID、擦除推迟数。 */
static volatile uint32_t flash_log_diag[16];
/* 记录写入确认与擦除失败时的读回，用于定位板上 SPI 故障。 */
static volatile uint32_t flash_log_io_diag[7];

/* OTA 扩展区大块读写缓冲置于静态区，避免挤占 netTask 栈空间。 */
static uint8_t ota_spi_tx[4U + FLASH_LOG_PAGE];
static uint8_t ota_spi_rx[4U + FLASH_LOG_PAGE];
static uint8_t ota_verify_page[FLASH_LOG_PAGE];

/* 采集任务只入队，网络任务在 Flash 提交成功后才移除队首。 */
static NetworkRecord flash_log_queue[FLASH_LOG_QUEUE_CAPACITY];
static uint16_t flash_log_queue_head;
static uint16_t flash_log_queue_count;
static uint32_t flash_log_queue_dropped;

void FlashLog_QueueSample(const NetworkRecord *record)
{
    int32_t lock = osKernelLock();
    if (flash_log_queue_count < FLASH_LOG_QUEUE_CAPACITY)
    {
        uint16_t tail = (flash_log_queue_head + flash_log_queue_count) % FLASH_LOG_QUEUE_CAPACITY;
        flash_log_queue[tail] = *record;
        ++flash_log_queue_count;
    }
    else
    {
        ++flash_log_queue_dropped;
    }
    osKernelRestoreLock(lock);
}

static HAL_StatusTypeDef Flash_Exchange(const uint8_t *tx, uint8_t *rx, uint16_t size)
{
    HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_RESET);
    HAL_StatusTypeDef result = HAL_SPI_TransmitReceive(&hspi1, tx, rx, size, 150);
    HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_SET);
    return result;
}

static HAL_StatusTypeDef Flash_ReadRegister(uint8_t command, uint8_t *value)
{
    const uint8_t tx[] = {command, 0xFF};
    uint8_t rx[sizeof(tx)] = {0};
    HAL_StatusTypeDef result = Flash_Exchange(tx, rx, sizeof(tx));
    *value = rx[1];
    return result;
}

static HAL_StatusTypeDef Flash_ReadStatus(uint8_t *status)
{
    return Flash_ReadRegister(0x05, status);
}

static uint32_t FlashLog_Address(uint16_t slot)
{
    return FLASH_LOG_BASE + (uint32_t)slot * FLASH_LOG_PAGE;
}

static HAL_StatusTypeDef FlashLog_Transfer(uint8_t command, uint32_t address,
                                            void *bytes, uint16_t length)
{
    uint8_t tx[4 + FLASH_LOG_CHUNK] = {
        command, (uint8_t)(address >> 16), (uint8_t)(address >> 8), (uint8_t)address
    };
    uint8_t rx[sizeof(tx)];
    if (command == 0x02)
    {
        memcpy(tx + 4, bytes, length);
    }
    HAL_StatusTypeDef result = Flash_Exchange(tx, rx, (uint16_t)(length + 4U));
    if (result == HAL_OK && (command == 0x03 || command == 0x3D))
    {
        memcpy(bytes, rx + 4, length);
    }
    return result;
}

static HAL_StatusTypeDef FlashLog_Read(uint32_t address, FlashLogEntry *entry)
{
    uint8_t *bytes = (uint8_t *)entry;
    for (uint16_t offset = 0; offset < sizeof(*entry); offset += FLASH_LOG_CHUNK)
    {
        uint16_t length = (uint16_t)(sizeof(*entry) - offset);
        if (length > FLASH_LOG_CHUNK) length = FLASH_LOG_CHUNK;
        HAL_StatusTypeDef result = FlashLog_Transfer(0x03, address + offset, bytes + offset, length);
        if (result != HAL_OK) return result;
    }
    return HAL_OK;
}

static uint32_t FlashLog_Crc(const FlashLogEntry *entry)
{
    const uint8_t *bytes = (const uint8_t *)entry;
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t index = 0; index < offsetof(FlashLogEntry, crc); ++index)
    {
        crc ^= bytes[index];
        for (uint8_t bit = 0; bit < 8; ++bit)
        {
            uint32_t mask = 0U - (crc & 1U);
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

static uint8_t FlashLog_IsErased(const FlashLogEntry *entry)
{
    const uint8_t *bytes = (const uint8_t *)entry;
    for (size_t index = 0; index < sizeof(*entry); ++index)
    {
        if (bytes[index] != 0xFF) return 0;
    }
    return 1;
}

static uint8_t FlashLog_IsCommitted(const FlashLogEntry *entry)
{
    return entry->magic == FLASH_LOG_MAGIC && entry->committed == 0U &&
           entry->crc == FlashLog_Crc(entry);
}

static uint8_t FlashLog_IsAcknowledged(uint16_t slot, uint32_t id)
{
    const uint32_t address = FlashLog_Address(slot) + FLASH_LOG_ACK_OFFSET;
    uint32_t marker[2];
    /* 编号和反码必须都相符，避免总线全零或全一被当成确认。 */
    for (uint8_t read = 0; read < 2U; ++read)
    {
        if (FlashLog_Transfer(0x03, address, marker, sizeof(marker)) != HAL_OK)
            return 0;
        if (marker[0] != id || marker[1] != ~id)
        {
            memcpy((void *)&flash_log_io_diag[0], marker, sizeof(marker));
            return 0;
        }
    }
    return 1;
}

static void FlashLog_FailAt(uint32_t line)
{
    char message[80];
    flash_log_diag[4] = line;
    flash_log_state = FLASH_LOG_DISABLED;
    SoftTimer_Stop(&flash_log_op_timer);
    SoftTimer_Stop(&flash_log_erase_wait_timer);
    int size = snprintf(message, sizeof(message), "FLASH log error line=%lu; persistent upload paused\r\n",
                        (unsigned long)line);
    if (size > 0 && size < (int)sizeof(message))
        Log_Transmit((const uint8_t *)message, (uint16_t)size, 100);
}
#define FlashLog_Fail() FlashLog_FailAt(__LINE__)

void FlashLog_Init(void)
{
    const uint8_t id_tx[] = {0x9F, 0xFF, 0xFF, 0xFF};
    uint8_t id_rx[sizeof(id_tx)] = {0};
    uint8_t status;
    uint32_t start = HAL_GetTick();
    do
    {
        if (Flash_ReadStatus(&status) != HAL_OK || (uint32_t)(HAL_GetTick() - start) >= 1000U)
        {
            FlashLog_Fail();
            return;
        }
        if (status & 1U) osDelay(1);
    }
    while (status & 1U);

    const uint8_t reset_enable = 0x66;
    const uint8_t reset = 0x99;
    uint8_t reset_reply;
    Flash_Exchange(&reset_enable, &reset_reply, 1);
    Flash_Exchange(&reset, &reset_reply, 1);
    osDelay(2);
    if (Flash_Exchange(id_tx, id_rx, sizeof(id_tx)) != HAL_OK ||
        id_rx[1] != 0xEF || id_rx[2] != 0x40 || id_rx[3] != 0x15)
    {
        FlashLog_Fail();
        return;
    }
    uint8_t status2, status3;
    Flash_ReadRegister(0x35, &status2);
    Flash_ReadRegister(0x15, &status3);
    flash_log_io_diag[5] = ((uint32_t)status3 << 16) | ((uint32_t)status2 << 8) | status;

    uint32_t newest_id = 0;
    uint32_t recovered = 0;
    memset(flash_log_committed_ids, 0, sizeof(flash_log_committed_ids));
    flash_sd_state = FLASH_SD_PROBING;
    flash_sd_probe_start_ms = HAL_GetTick();
    for (uint16_t slot = 0; slot < FLASH_LOG_SLOTS; ++slot)
    {
        FlashLogEntry entry;
        uint8_t read_ok = 0;
        uint8_t blank = 0;
        uint8_t committed = 0;
        for (uint8_t attempt = 0; attempt < 3U; ++attempt)
        {
            if (FlashLog_Read(FlashLog_Address(slot), &entry) != HAL_OK) continue;
            read_ok = 1;
            blank = FlashLog_IsErased(&entry);
            committed = FlashLog_IsCommitted(&entry);
            if (blank || committed) break;
        }
        if (!read_ok)
        {
            FlashLog_Fail();
            return;
        }
        flash_log_used[slot] = !blank;
        if (committed)
        {
            ++recovered;
            flash_log_committed_ids[slot] = entry.id;
            if (entry.id != 0U && !FlashLog_IsAcknowledged(slot, entry.id))
            {
                flash_log_pending_ids[slot] = entry.id;
                ++flash_log_diag[11];
            }
            if (recovered == 1U || (int32_t)(entry.id - newest_id) > 0)
            {
                newest_id = entry.id;
                flash_log_newest_slot = slot;
                flash_log_slot = (uint16_t)((slot + 1U) % FLASH_LOG_SLOTS);
            }
        }
    }
    flash_log_diag[0] = recovered;
    flash_log_diag[1] = newest_id;
    flash_log_diag[3] = newest_id;
    flash_log_diag[13] = flash_log_diag[11];
    SoftTimer_Stop(&flash_log_op_timer);
    SoftTimer_Stop(&flash_log_erase_wait_timer);
    SoftTimer_Stop(&flash_log_append_retry_timer);
    flash_log_state = FLASH_LOG_READY;
    char message[80];
    int size = snprintf(message, sizeof(message), "FLASH log recovered=%lu last_id=%lu pending=%lu\r\n",
                        (unsigned long)recovered, (unsigned long)newest_id,
                        (unsigned long)flash_log_diag[13]);
    if (size > 0 && size < (int)sizeof(message))
        Log_Transmit((const uint8_t *)message, (uint16_t)size, 100);
}

static uint8_t FlashLog_Write(uint8_t command, uint32_t address, void *bytes,
                              uint16_t length, FlashLogState next_state)
{
    const uint8_t enable = 0x06;
    uint8_t reply;
    uint8_t status;
    if (Flash_Exchange(&enable, &reply, 1) != HAL_OK ||
        Flash_ReadStatus(&status) != HAL_OK || (status & 3U) != 2U ||
        FlashLog_Transfer(command, address, bytes, length) != HAL_OK)
    {
        FlashLog_Fail();
        return 0;
    }
    flash_log_state = next_state;
    if ((next_state == FLASH_LOG_ERASING || next_state == FLASH_LOG_ACKNOWLEDGING) &&
        Flash_ReadStatus(&status) == HAL_OK)
    {
        flash_log_io_diag[next_state == FLASH_LOG_ERASING ? 3 : 4] = status;
        uint8_t locked;
        if (FlashLog_Transfer(0x3D, address, &locked, sizeof(locked)) == HAL_OK)
        {
            flash_log_io_diag[6] = locked;
        }
    }
    SoftTimer_Start(&flash_log_op_timer, HAL_GetTick(), 1000U);
    return 1;
}

uint8_t FlashLog_Acknowledge(uint16_t slot)
{
    if (flash_log_state != FLASH_LOG_READY || slot >= FLASH_LOG_SLOTS) return 0;
    flash_log_ack_slot = slot;
    flash_log_ack_marker[0] = flash_log_pending_ids[slot];
    flash_log_ack_marker[1] = ~flash_log_ack_marker[0];
    return FlashLog_Write(0x02, FlashLog_Address(slot) + FLASH_LOG_ACK_OFFSET,
                         flash_log_ack_marker, sizeof(flash_log_ack_marker), FLASH_LOG_ACKNOWLEDGING);
}

static void FlashLog_AbandonPage(uint32_t phase)
{
    flash_log_diag[7] = phase;
    flash_log_diag[8] = flash_log_slot;
    flash_log_used[flash_log_slot] = 1;
    flash_log_slot = (uint16_t)((flash_log_slot + 1U) % FLASH_LOG_SLOTS);
    ++flash_log_diag[6];
    SoftTimer_Stop(&flash_log_op_timer);
    flash_log_state = FLASH_LOG_READY;
    if (++flash_log_bad_pages >= 3U) FlashLog_Fail();
}

static uint16_t FlashLog_ChunkLength(void)
{
    uint16_t left = (uint16_t)(offsetof(FlashLogEntry, committed) - flash_log_offset);
    return left > FLASH_LOG_CHUNK ? FLASH_LOG_CHUNK : left;
}

static void FlashLog_ProgramChunk(void)
{
    uint8_t *bytes = (uint8_t *)&flash_log_pending;
    FlashLog_Write(0x02, FlashLog_Address(flash_log_slot) + flash_log_offset,
                   bytes + flash_log_offset, FlashLog_ChunkLength(), FLASH_LOG_PROGRAMMING);
}

static uint8_t FlashLog_PageIsErased(uint16_t slot)
{
    const uint32_t address = FlashLog_Address(slot);
    static const uint8_t erased_marker[FLASH_LOG_ACK_SIZE] = {
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
    };
    for (uint8_t attempt = 0; attempt < 3U; ++attempt)
    {
        FlashLogEntry entry;
        uint8_t marker[FLASH_LOG_ACK_SIZE];
        if (FlashLog_Read(address, &entry) != HAL_OK) continue;
        if (!FlashLog_IsErased(&entry))
        {
            flash_log_io_diag[2] = entry.magic;
            continue;
        }
        if (FlashLog_Transfer(0x03, address + FLASH_LOG_ACK_OFFSET, marker, sizeof(marker)) != HAL_OK)
            continue;
        if (memcmp(marker, erased_marker, sizeof(marker)) == 0) return 1;
        memcpy((void *)&flash_log_io_diag[2], marker, sizeof(uint32_t));
    }
    return 0;
}

static void FlashLog_EraseSector(void)
{
    /* 从旧扇区腾空间，并保留包含最后一条有效记录的扇区。 */
    if (flash_log_slot / FLASH_LOG_SECTOR == flash_log_newest_slot / FLASH_LOG_SECTOR)
    {
        FlashLog_Fail();
        return;
    }
    if (flash_log_erase_attempts >= 3U)
    {
        static const uint8_t message[] = "FLASH sector erase verification failed; retry in 2s\r\n";
        ++flash_log_diag[15];
        SoftTimer_Start(&flash_log_append_retry_timer, HAL_GetTick(), 2000U);
        SoftTimer_Stop(&flash_log_op_timer);
        flash_log_state = FLASH_LOG_READY;
        Log_Transmit(message, sizeof(message) - 1U, 100);
        return;
    }
    ++flash_log_erase_attempts;
    if (FlashLog_Write(0x20, FlashLog_Address(flash_log_slot), NULL, 0, FLASH_LOG_ERASING))
        SoftTimer_Start(&flash_log_erase_wait_timer, HAL_GetTick(), 60U);
}

static void FlashLog_Program(void)
{
    if (!FlashLog_PageIsErased(flash_log_slot))
    {
        FlashLog_AbandonPage(1);
        return;
    }
    flash_log_offset = 0;
    FlashLog_ProgramChunk();
}

static void FlashLog_Start(const NetworkRecord *record)
{
    if (flash_log_state != FLASH_LOG_READY) return;
    uint32_t id = flash_log_diag[3] + 1U;
    if (id == 0U) id = 1U;
    flash_log_pending = (FlashLogEntry){
        .magic = FLASH_LOG_MAGIC, .id = id, .sample = *record
    };
    flash_log_pending.crc = FlashLog_Crc(&flash_log_pending);
    flash_log_erase_attempts = 0;

    /* 重启后跳过写了一半的页，进入下一个扇区时才允许回收旧页。 */
    while (flash_log_slot % FLASH_LOG_SECTOR != 0U && flash_log_used[flash_log_slot])
    {
        flash_log_slot = (uint16_t)((flash_log_slot + 1U) % FLASH_LOG_SLOTS);
    }
    if (flash_log_slot % FLASH_LOG_SECTOR == 0U)
    {
        /* 1. 扇区内仍有网络未 ACK 数据时等待确认，避免回收覆盖。 */
        for (uint16_t slot = flash_log_slot; slot < flash_log_slot + FLASH_LOG_SECTOR; ++slot)
        {
            if (flash_log_pending_ids[slot] != 0U) return;
        }
        /* 2. 开机 3s SD 探测期内禁止擦除可能尚未归档的扇区。 */
        if (flash_sd_state == FLASH_SD_PROBING)
        {
            if ((uint32_t)(HAL_GetTick() - flash_sd_probe_start_ms) < 3000U) return;
            flash_sd_state = FLASH_SD_OFFLINE;
        }
        /* 3. SD 在线时须等待扇区内全部记录 id <= flash_sd_acked_id 才允许回收。 */
        uint32_t lost_in_sector = 0U;
        for (uint16_t slot = flash_log_slot; slot < flash_log_slot + FLASH_LOG_SECTOR; ++slot)
        {
            uint32_t cid = flash_log_committed_ids[slot];
            if (cid != 0U && (flash_sd_acked_id == 0U || (int32_t)(cid - flash_sd_acked_id) > 0))
            {
                if (flash_sd_state == FLASH_SD_ONLINE) return;
                ++lost_in_sector;
            }
        }
        for (uint16_t slot = flash_log_slot; slot < flash_log_slot + FLASH_LOG_SECTOR; ++slot)
        {
            if (flash_log_used[slot] || !FlashLog_PageIsErased(slot))
            {
                flash_sd_pending_erase_gap = lost_in_sector;
                FlashLog_EraseSector();
                return;
            }
        }
    }
    FlashLog_Program();
}

void FlashLog_Pump(void)
{
    if (flash_log_state != FLASH_LOG_READY)
    {
        flash_log_last_pump_status = FLASH_PUMP_NOT_READY;
        return;
    }
    if (SoftTimer_IsRunning(&flash_log_append_retry_timer, HAL_GetTick()))
    {
        flash_log_last_pump_status = FLASH_PUMP_BACKOFF;
        return;
    }
    NetworkRecord record;
    int32_t lock = osKernelLock();
    uint16_t count = flash_log_queue_count;
    if (count != 0U) record = flash_log_queue[flash_log_queue_head];
    osKernelRestoreLock(lock);
    if (count == 0U)
    {
        flash_log_last_pump_status = FLASH_PUMP_QUEUE_EMPTY;
        return;
    }
    flash_log_last_pump_status = FLASH_PUMP_STARTED;
    FlashLog_Start(&record);
}

FlashLogPumpStatus FlashLog_GetLastPumpStatus(void)
{
    return flash_log_last_pump_status;
}

/* 每次只查询一次状态。Flash 内部忙时，网络任务可以继续使用 W5500。 */
void FlashLog_Service(void)
{
    if (flash_log_state < FLASH_LOG_ERASING) return;
    uint8_t status;
    if (Flash_ReadStatus(&status) != HAL_OK)
    {
        FlashLog_Fail();
        return;
    }
    uint32_t now = HAL_GetTick();
    if (status & 1U)
    {
        if (SoftTimer_HasExpired(&flash_log_op_timer, now)) FlashLog_Fail();
        return;
    }
    if (flash_log_state == FLASH_LOG_ACKNOWLEDGING)
    {
        if (FlashLog_IsAcknowledged(flash_log_ack_slot, flash_log_pending_ids[flash_log_ack_slot]))
        {
            flash_log_diag[14] = flash_log_pending_ids[flash_log_ack_slot];
            flash_log_pending_ids[flash_log_ack_slot] = 0;
            --flash_log_diag[11];
            ++flash_log_diag[12];
        }
        /* 读回未确认时保留队首，下次发布后再写标记。 */
        SoftTimer_Stop(&flash_log_op_timer);
        flash_log_state = FLASH_LOG_READY;
        return;
    }
    if (flash_log_state == FLASH_LOG_ERASING)
    {
        if (SoftTimer_IsRunning(&flash_log_erase_wait_timer, now)) return;
        for (uint16_t slot = flash_log_slot; slot < flash_log_slot + FLASH_LOG_SECTOR; ++slot)
        {
            if (!FlashLog_PageIsErased(slot))
            {
                flash_log_diag[8] = slot;
                FlashLog_EraseSector();
                return;
            }
        }
        memset(&flash_log_used[flash_log_slot], 0, FLASH_LOG_SECTOR);
        memset(&flash_log_committed_ids[flash_log_slot], 0,
               FLASH_LOG_SECTOR * sizeof(flash_log_committed_ids[0]));
        flash_sd_gap_count += flash_sd_pending_erase_gap;
        flash_sd_pending_erase_gap = 0U;
        ++flash_log_diag[10];
        FlashLog_Program();
        return;
    }

    uint32_t address = FlashLog_Address(flash_log_slot);
    if (flash_log_state == FLASH_LOG_PROGRAMMING)
    {
        uint16_t length = FlashLog_ChunkLength();
        flash_log_offset += length;
        if (flash_log_offset < offsetof(FlashLogEntry, committed))
        {
            FlashLog_ProgramChunk();
            return;
        }
    }

    FlashLogEntry expected = flash_log_pending;
    if (flash_log_state == FLASH_LOG_PROGRAMMING) expected.committed = UINT32_MAX;
    uint8_t verified = 0;
    for (uint8_t attempt = 0; attempt < 3U; ++attempt)
    {
        FlashLogEntry readback;
        if (FlashLog_Read(address, &readback) != HAL_OK) continue;
        if (memcmp(&expected, &readback, sizeof(readback)) == 0)
        {
            verified = 1;
            break;
        }
        const uint8_t *want = (const uint8_t *)&expected;
        const uint8_t *actual = (const uint8_t *)&readback;
        size_t first = 0;
        while (first < sizeof(expected) && want[first] == actual[first]) ++first;
        if (first < sizeof(expected))
            flash_log_diag[9] = ((uint32_t)first << 16) | ((uint32_t)want[first] << 8) | actual[first];
    }
    if (!verified)
    {
        FlashLog_AbandonPage(flash_log_state == FLASH_LOG_PROGRAMMING ? 2U : 3U);
        return;
    }
    if (flash_log_state == FLASH_LOG_PROGRAMMING)
    {
        FlashLog_Write(0x02, address + offsetof(FlashLogEntry, committed),
                       &flash_log_pending.committed, sizeof(expected.committed), FLASH_LOG_COMMITTING);
        return;
    }
    flash_log_used[flash_log_slot] = 1;
    flash_log_pending_ids[flash_log_slot] = flash_log_pending.id;
    flash_log_committed_ids[flash_log_slot] = flash_log_pending.id;
    ++flash_log_diag[11];
    flash_log_newest_slot = flash_log_slot;
    flash_log_slot = (uint16_t)((flash_log_slot + 1U) % FLASH_LOG_SLOTS);
    flash_log_diag[3] = flash_log_pending.id;
    ++flash_log_diag[2];
    int32_t lock = osKernelLock();
    flash_log_queue_head = (flash_log_queue_head + 1U) % FLASH_LOG_QUEUE_CAPACITY;
    --flash_log_queue_count;
    osKernelRestoreLock(lock);
    flash_log_bad_pages = 0;
    SoftTimer_Stop(&flash_log_op_timer);
    flash_log_state = FLASH_LOG_READY;
}

HAL_StatusTypeDef Flash_ReadId(uint8_t id[3])
{
    const uint8_t tx[4] = {0x9F, 0xFF, 0xFF, 0xFF};
    uint8_t rx[4] = {0};
    HAL_StatusTypeDef status = Flash_Exchange(tx, rx, sizeof(tx));
    memcpy(id, &rx[1], sizeof(rx) - 1U);
    return status;
}

uint32_t FlashLog_GetPendingCount(void)
{
    return flash_log_diag[11];
}

uint8_t FlashLog_IsBusy(void)
{
    return flash_log_state >= FLASH_LOG_ERASING;
}

void FlashLog_RecordTcpSend(void)
{
    if (FlashLog_IsBusy())
    {
        ++flash_log_diag[5];
    }
}

FlashLogReadResult FlashLog_ReadOldest(FlashLogRecord *record)
{
    if (flash_log_state != FLASH_LOG_READY || !flash_log_diag[11]) return FLASH_LOG_READ_EMPTY;
    uint16_t oldest_slot = FLASH_LOG_SLOTS;
    uint32_t oldest_id = 0;
    for (uint16_t slot = 0; slot < FLASH_LOG_SLOTS; ++slot)
    {
        uint32_t id = flash_log_pending_ids[slot];
        if (id != 0U && (oldest_slot == FLASH_LOG_SLOTS || (int32_t)(id - oldest_id) < 0))
        {
            oldest_slot = slot;
            oldest_id = id;
        }
    }
    if (oldest_slot == FLASH_LOG_SLOTS) return FLASH_LOG_READ_EMPTY;

    FlashLogEntry entry;
    uint8_t valid = 0;
    for (uint8_t attempt = 0; attempt < 3U; ++attempt)
    {
        if (FlashLog_Read(FlashLog_Address(oldest_slot), &entry) == HAL_OK &&
            FlashLog_IsCommitted(&entry) && entry.id == oldest_id)
        {
            valid = 1;
            break;
        }
    }
    if (!valid) return FLASH_LOG_READ_FAILED;

    int32_t lock = osKernelLock();
    uint32_t dropped = flash_log_queue_dropped;
    osKernelRestoreLock(lock);

    uint8_t recovered = flash_log_diag[0] != 0U &&
        (int32_t)(entry.id - flash_log_diag[1]) <= 0;

    record->sample = entry.sample;
    record->id = entry.id;
    record->cache_dropped = dropped;
    record->slot = oldest_slot;
    record->recovered = recovered;
    return FLASH_LOG_READ_READY;
}

void FlashLog_SetSdState(FlashSdSyncState state, uint32_t acked_id, uint8_t reset_watermark)
{
    flash_sd_state = state;
    if (state == FLASH_SD_PROBING)
    {
        flash_sd_probe_start_ms = HAL_GetTick();
    }
    if (state == FLASH_SD_ONLINE)
    {
        uint32_t newest = flash_log_diag[3];
        if (reset_watermark != 0U)
        {
            /* 新挂载或换卡时无条件重置本地归档水位，绝不继承旧卡或超前 ID。 */
            if (newest == 0U || acked_id == 0U || (int32_t)(newest - acked_id) < 0)
            {
                flash_sd_acked_id = 0U;
            }
            else
            {
                flash_sd_acked_id = acked_id;
            }
        }
        else if (acked_id != 0U)
        {
            if (newest != 0U && (int32_t)(newest - acked_id) < 0)
            {
                flash_sd_acked_id = 0U;
            }
            else if (flash_sd_acked_id == 0U || (int32_t)(acked_id - flash_sd_acked_id) > 0)
            {
                flash_sd_acked_id = acked_id;
            }
        }
    }
}

FlashLogReadResult FlashLog_ReadNextForSd(uint32_t after_id, FlashLogRecord *record)
{
    if (flash_log_state != FLASH_LOG_READY || record == NULL)
    {
        return FLASH_LOG_READ_EMPTY;
    }

    uint16_t best_slot = FLASH_LOG_SLOTS;
    uint32_t best_id = 0U;
    for (uint16_t slot = 0U; slot < FLASH_LOG_SLOTS; ++slot)
    {
        uint32_t cid = flash_log_committed_ids[slot];
        if (cid != 0U &&
            (after_id == 0U || (int32_t)(cid - after_id) > 0) &&
            (best_slot == FLASH_LOG_SLOTS || (int32_t)(cid - best_id) < 0))
        {
            best_slot = slot;
            best_id = cid;
        }
    }
    if (best_slot == FLASH_LOG_SLOTS)
    {
        return FLASH_LOG_READ_EMPTY;
    }

    FlashLogEntry entry;
    uint8_t valid = 0U;
    for (uint8_t attempt = 0U; attempt < 3U; ++attempt)
    {
        if (FlashLog_Read(FlashLog_Address(best_slot), &entry) == HAL_OK &&
            FlashLog_IsCommitted(&entry) && entry.id == best_id)
        {
            valid = 1U;
            break;
        }
    }
    if (!valid)
    {
        return FLASH_LOG_READ_FAILED;
    }

    int32_t lock = osKernelLock();
    uint32_t dropped = flash_log_queue_dropped;
    osKernelRestoreLock(lock);

    record->sample = entry.sample;
    record->id = entry.id;
    record->cache_dropped = dropped;
    record->slot = best_slot;
    record->recovered = 0U;
    return FLASH_LOG_READ_READY;
}

uint32_t FlashLog_GetSdPendingCount(void)
{
    uint32_t pending = 0U;
    for (uint16_t slot = 0U; slot < FLASH_LOG_SLOTS; ++slot)
    {
        uint32_t cid = flash_log_committed_ids[slot];
        if (cid != 0U && (flash_sd_acked_id == 0U || (int32_t)(cid - flash_sd_acked_id) > 0))
        {
            ++pending;
        }
    }
    return pending;
}

uint32_t FlashLog_GetSdGapCount(void)
{
    return flash_sd_gap_count;
}

uint32_t FlashLog_GetSdAckedId(void)
{
    return flash_sd_acked_id;
}

uint32_t FlashLog_GetNewestId(void)
{
    return flash_log_diag[3];
}

uint8_t FlashLog_IsHighWater(void)
{
    if (FlashLog_GetSdPendingCount() >= (FLASH_LOG_SLOTS / 2U))
    {
        return 1U;
    }

    uint16_t cur_sec_base = (uint16_t)((flash_log_slot / FLASH_LOG_SECTOR) * FLASH_LOG_SECTOR);
    uint16_t offset_in_sec = (uint16_t)(flash_log_slot % FLASH_LOG_SECTOR);
    if (offset_in_sec != 0U && offset_in_sec < (FLASH_LOG_SECTOR - 2U))
    {
        return 0U;
    }

    uint16_t check_base = offset_in_sec == 0U
                              ? cur_sec_base
                              : (uint16_t)((cur_sec_base + FLASH_LOG_SECTOR) % FLASH_LOG_SLOTS);
    for (uint16_t slot = check_base; slot < check_base + FLASH_LOG_SECTOR; ++slot)
    {
        uint32_t cid = flash_log_committed_ids[slot];
        if (cid != 0U && (flash_sd_acked_id == 0U || (int32_t)(cid - flash_sd_acked_id) > 0))
        {
            return 1U;
        }
    }
    return 0U;
}

static uint8_t FlashOta_WaitReady(uint32_t timeout_ms)
{
    uint32_t start = HAL_GetTick();
    uint8_t status = 0xFFU;
    do
    {
        if (Flash_ReadStatus(&status) != HAL_OK) return 0U;
        if ((status & 0x01U) == 0U) return 1U;
        osDelay(2U);
    } while ((uint32_t)(HAL_GetTick() - start) < timeout_ms);
    return 0U;
}

static uint8_t FlashOta_WriteEnable(void)
{
    const uint8_t enable = 0x06U;
    uint8_t reply = 0U;
    uint8_t status = 0U;
    if (Flash_Exchange(&enable, &reply, 1U) != HAL_OK ||
        Flash_ReadStatus(&status) != HAL_OK)
    {
        return 0U;
    }
    return (status & 0x03U) == 0x02U ? 1U : 0U;
}

uint8_t FlashOta_Read(uint32_t addr, uint8_t *data, uint32_t length)
{
    if (FlashLog_IsBusy() || data == NULL || length == 0U ||
        addr >= OTA_EXT_LOG_GUARD_ADDR || length > (OTA_EXT_LOG_GUARD_ADDR - addr))
    {
        return 0U;
    }
    uint32_t offset = 0U;
    while (offset < length)
    {
        uint16_t chunk = (uint16_t)((length - offset) > FLASH_LOG_PAGE ? FLASH_LOG_PAGE : (length - offset));
        uint32_t cur = addr + offset;
        ota_spi_tx[0] = 0x03U;
        ota_spi_tx[1] = (uint8_t)(cur >> 16);
        ota_spi_tx[2] = (uint8_t)(cur >> 8);
        ota_spi_tx[3] = (uint8_t)cur;
        memset(&ota_spi_tx[4], 0xFF, chunk);
        if (Flash_Exchange(ota_spi_tx, ota_spi_rx, (uint16_t)(4U + chunk)) != HAL_OK)
        {
            return 0U;
        }
        memcpy(data + offset, &ota_spi_rx[4], chunk);
        offset += chunk;
    }
    return 1U;
}

uint8_t FlashOta_EraseSector4K(uint32_t addr)
{
    if (flash_log_state != FLASH_LOG_READY || (addr & 0xFFFU) != 0U ||
        addr >= OTA_EXT_LOG_GUARD_ADDR || (addr + 4096UL) > OTA_EXT_LOG_GUARD_ADDR)
    {
        return 0U;
    }
    if (!FlashOta_WaitReady(500U) || !FlashOta_WriteEnable())
    {
        return 0U;
    }
    uint8_t tx[4] = {
        0x20U, (uint8_t)(addr >> 16), (uint8_t)(addr >> 8), (uint8_t)addr
    };
    uint8_t rx[4] = {0};
    if (Flash_Exchange(tx, rx, 4U) != HAL_OK || !FlashOta_WaitReady(1000U))
    {
        return 0U;
    }
    for (uint32_t p = 0U; p < 4096UL; p += FLASH_LOG_PAGE)
    {
        if (!FlashOta_Read(addr + p, ota_verify_page, FLASH_LOG_PAGE))
        {
            return 0U;
        }
        for (uint16_t i = 0U; i < FLASH_LOG_PAGE; ++i)
        {
            if (ota_verify_page[i] != 0xFFU) return 0U;
        }
    }
    return 1U;
}

uint8_t FlashOta_WritePage(uint32_t addr, const uint8_t *data, uint16_t length)
{
    if (flash_log_state != FLASH_LOG_READY || data == NULL || length == 0U ||
        length > FLASH_LOG_PAGE || ((addr & (FLASH_LOG_PAGE - 1U)) + length) > FLASH_LOG_PAGE ||
        addr >= OTA_EXT_LOG_GUARD_ADDR || length > (OTA_EXT_LOG_GUARD_ADDR - addr))
    {
        return 0U;
    }
    if (!FlashOta_WaitReady(200U) || !FlashOta_WriteEnable())
    {
        return 0U;
    }
    ota_spi_tx[0] = 0x02U;
    ota_spi_tx[1] = (uint8_t)(addr >> 16);
    ota_spi_tx[2] = (uint8_t)(addr >> 8);
    ota_spi_tx[3] = (uint8_t)addr;
    memcpy(&ota_spi_tx[4], data, length);
    if (Flash_Exchange(ota_spi_tx, ota_spi_rx, (uint16_t)(4U + length)) != HAL_OK ||
        !FlashOta_WaitReady(200U))
    {
        return 0U;
    }
    if (!FlashOta_Read(addr, ota_verify_page, length))
    {
        return 0U;
    }
    return memcmp(data, ota_verify_page, length) == 0 ? 1U : 0U;
}
