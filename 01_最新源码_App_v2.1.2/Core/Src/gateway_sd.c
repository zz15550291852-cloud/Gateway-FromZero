/* 32GB TF 卡每日 CSV 归档任务、断电坏尾截断自愈与热插拔隔离。 */
#include "gateway_sd.h"
#include "sd_diskio_dma.h"
#include "gateway_clock.h"
#include "gateway_rtc.h"
#include "flash_log.h"
#include "ota_shared.h"
#include "ff.h"
#include "cmsis_os.h"
#include <stdio.h>
#include <string.h>

#define SD_BATCH_CAPACITY    16U
#define SD_FLUSH_INTERVAL_MS 60000U
#define SD_RETRY_INTERVAL_MS 5000U
#define SD_FEED_QUEUE_DEPTH  16U
#define SD_REP_QUEUE_DEPTH   8U
#define SD_LINE_MAX_LEN      160U

typedef enum
{
    SD_EVT_ONLINE = 1,
    SD_EVT_ARCHIVED,
    SD_EVT_OFFLINE
} SdReportType;

typedef struct
{
    SdReportType type;
    uint32_t id;
    uint32_t gen;
} SdSyncReport;

/* 全部大对象显式置于主 SRAM 静态区并 4 字节对齐，严禁进入局部栈或 CCMRAM。 */
static __ALIGNED(4) FATFS sd_fs;
static __ALIGNED(4) FIL sd_fil;
static __ALIGNED(4) DIR sd_dir;
static __ALIGNED(4) FILINFO sd_fno;
static __ALIGNED(4) uint8_t sd_tail_buf[2048];
static FlashLogRecord sd_batch[SD_BATCH_CAPACITY];
static char sd_write_buf[2560];
static char sd_batch_path[40];
static char sd_verified_path[40];

static osThreadId_t sd_task_handle;
static osMessageQueueId_t sd_feed_queue;
static osMessageQueueId_t sd_report_queue;

static GatewaySdState sd_state = SD_STATE_PROBING;
static uint32_t sd_archived_id;
static uint32_t sd_truncations;
static uint32_t sd_io_errors;
static uint32_t sd_free_mb;
static uint32_t sd_total_mb;
static uint8_t sd_mounted;
static uint32_t sd_mount_gen;

/* 仅 netTask 访问的投喂游标、挂载代次及高水位信号。 */
static uint32_t net_fed_id;
static uint32_t net_sd_gen;
static uint8_t net_sd_online;
static volatile uint8_t sd_high_water_hint;

static void Sd_PostReport(SdReportType type, uint32_t id, uint32_t gen)
{
    if (sd_report_queue != NULL)
    {
        SdSyncReport rep = {.type = type, .id = id, .gen = gen};
        (void)osMessageQueuePut(sd_report_queue, &rep, 0U, 0U);
    }
}

static void Sd_SetSharedState(GatewaySdState new_state, uint32_t archived_id)
{
    int32_t lock = osKernelLock();
    sd_state = new_state;
    sd_archived_id = archived_id;
    osKernelRestoreLock(lock);
}

static void Sd_BuildCsvPath(const FlashLogRecord *rec, char *out, size_t cap)
{
    if (rec != NULL && rec->sample.time_valid)
    {
        GatewayDateTime dt;
        GatewayRtc_UtcToDateTime(rec->sample.unix_time + 8UL * 3600UL, &dt);
        snprintf(out, cap, "0:/LOGS/%04u/%02u/%02u.CSV",
                 (unsigned int)(dt.year % 10000U),
                 (unsigned int)(dt.month % 100U),
                 (unsigned int)(dt.day % 100U));
    }
    else
    {
        snprintf(out, cap, "0:/LOGS/UNSYNC/BOOT.CSV");
    }
}

static uint8_t Sd_IsDigits(const char *s, size_t len)
{
    for (size_t i = 0U; i < len; ++i)
    {
        if (s[i] < '0' || s[i] > '9') return 0U;
    }
    return len > 0U ? 1U : 0U;
}

static uint8_t Sd_ParseHex32(const char *s, size_t len, uint32_t *out)
{
    if (len != 8U) return 0U;
    uint32_t val = 0U;
    for (size_t i = 0U; i < 8U; ++i)
    {
        char c = s[i];
        uint32_t nibble;
        if (c >= '0' && c <= '9') nibble = (uint32_t)(c - '0');
        else if (c >= 'A' && c <= 'F') nibble = (uint32_t)(c - 'A' + 10);
        else if (c >= 'a' && c <= 'f') nibble = (uint32_t)(c - 'a' + 10);
        else return 0U;
        val = (val << 4) | nibble;
    }
    *out = val;
    return 1U;
}

static uint8_t Sd_VerifyCsvLine(const char *line, size_t len, uint32_t *line_id, uint8_t *is_header)
{
    *is_header = 0U;
    while (len > 0U && (line[len - 1U] == '\r' || line[len - 1U] == '\n'))
    {
        --len;
    }
    if (len == 0U)
    {
        return 0U;
    }
    static const char hdr[] = "id,utc,tv,qual,hum_x10,temp_x10,relay,q_drop,c_drop,replay,crc32";
    if (len == sizeof(hdr) - 1U && memcmp(line, hdr, sizeof(hdr) - 1U) == 0)
    {
        *is_header = 1U;
        return 1U;
    }

    const char *last_comma = NULL;
    for (size_t i = len; i > 0U; --i)
    {
        if (line[i - 1U] == ',')
        {
            last_comma = &line[i - 1U];
            break;
        }
    }
    if (last_comma == NULL || last_comma == line)
    {
        return 0U;
    }
    size_t body_len = (size_t)(last_comma - line);
    size_t hex_len = len - body_len - 1U;
    uint32_t file_crc = 0U;
    if (!Sd_ParseHex32(last_comma + 1, hex_len, &file_crc))
    {
        return 0U;
    }
    if (Ota_Crc32(line, body_len) != file_crc)
    {
        return 0U;
    }

    const char *first_comma = memchr(line, ',', body_len);
    if (first_comma == NULL || !Sd_IsDigits(line, (size_t)(first_comma - line)))
    {
        return 0U;
    }
    uint32_t id = 0U;
    for (const char *p = line; p < first_comma; ++p)
    {
        id = id * 10U + (uint32_t)(*p - '0');
    }
    if (id == 0U)
    {
        return 0U;
    }
    *line_id = id;
    return 1U;
}

static FRESULT Sd_RepairAndFindMaxId(const char *path, uint32_t *max_id)
{
    FRESULT fr = f_open(&sd_fil, path, FA_READ | FA_WRITE);
    if (fr == FR_NO_FILE || fr == FR_NO_PATH)
    {
        return FR_OK;
    }
    if (fr != FR_OK)
    {
        return fr;
    }

    FSIZE_t fsize = f_size(&sd_fil);
    if (fsize == 0U)
    {
        (void)f_close(&sd_fil);
        return FR_OK;
    }

    FSIZE_t base_off = fsize > sizeof(sd_tail_buf) ? (fsize - sizeof(sd_tail_buf)) : 0U;
    UINT want = (UINT)(fsize - base_off);
    UINT br = 0U;
    fr = f_lseek(&sd_fil, base_off);
    if (fr == FR_OK)
    {
        fr = f_read(&sd_fil, sd_tail_buf, want, &br);
    }
    if (fr != FR_OK)
    {
        (void)f_close(&sd_fil);
        return fr;
    }

    UINT pos = 0U;
    if (base_off > 0U)
    {
        while (pos < br && sd_tail_buf[pos] != '\n')
        {
            ++pos;
        }
        if (pos < br)
        {
            ++pos;
        }
    }

    FSIZE_t good_end = base_off + pos;
    uint32_t file_max_id = 0U;
    while (pos < br)
    {
        UINT line_start = pos;
        UINT nl_pos = pos;
        while (nl_pos < br && sd_tail_buf[nl_pos] != '\n')
        {
            ++nl_pos;
        }
        if (nl_pos >= br)
        {
            /* 末尾缺少换行符：断电半截行，停止并截断此处。 */
            break;
        }
        UINT line_len = nl_pos - line_start + 1U;
        uint32_t lid = 0U;
        uint8_t is_hdr = 0U;
        if (!Sd_VerifyCsvLine((const char *)&sd_tail_buf[line_start], line_len, &lid, &is_hdr))
        {
            break;
        }
        if (!is_hdr && (file_max_id == 0U || (int32_t)(lid - file_max_id) > 0))
        {
            file_max_id = lid;
        }
        pos = nl_pos + 1U;
        good_end = base_off + pos;
    }

    if (good_end < fsize && (base_off == 0U || good_end > base_off))
    {
        fr = f_lseek(&sd_fil, good_end);
        if (fr == FR_OK) fr = f_truncate(&sd_fil);
        if (fr == FR_OK) fr = f_sync(&sd_fil);
        if (fr == FR_OK) ++sd_truncations;
    }

    FRESULT cfr = f_close(&sd_fil);
    if (fr == FR_OK) fr = cfr;
    if (fr == FR_OK && file_max_id != 0U &&
        (*max_id == 0U || (int32_t)(file_max_id - *max_id) > 0))
    {
        *max_id = file_max_id;
    }
    return fr;
}

static FRESULT Sd_PickSubEntry(const char *dir_path, uint8_t want_dir, uint8_t pick_max,
                               size_t digits_len, const char *ext, char *best_name, size_t cap)
{
    best_name[0] = '\0';
    FRESULT fr = f_opendir(&sd_dir, dir_path);
    if (fr == FR_NO_PATH || fr == FR_NO_FILE)
    {
        return FR_OK;
    }
    if (fr != FR_OK)
    {
        return fr;
    }

    for (;;)
    {
        fr = f_readdir(&sd_dir, &sd_fno);
        if (fr != FR_OK || sd_fno.fname[0] == '\0')
        {
            break;
        }
        uint8_t is_dir = (sd_fno.fattrib & AM_DIR) ? 1U : 0U;
        if (is_dir != want_dir) continue;
        size_t nlen = strlen(sd_fno.fname);
        if (!Sd_IsDigits(sd_fno.fname, digits_len)) continue;
        if (ext != NULL)
        {
            size_t elen = strlen(ext);
            if (nlen != digits_len + elen || strcmp(sd_fno.fname + digits_len, ext) != 0)
            {
                continue;
            }
        }
        else if (nlen != digits_len)
        {
            continue;
        }

        if (best_name[0] == '\0' ||
            (pick_max ? (strcmp(sd_fno.fname, best_name) > 0) : (strcmp(sd_fno.fname, best_name) < 0)))
        {
            snprintf(best_name, cap, "%s", sd_fno.fname);
        }
    }

    FRESULT cfr = f_closedir(&sd_dir);
    return fr != FR_OK ? fr : cfr;
}

static FRESULT Sd_ScanAndRepairStartup(uint32_t *out_max_id)
{
    *out_max_id = 0U;
    FRESULT fr = Sd_RepairAndFindMaxId("0:/LOGS/UNSYNC/BOOT.CSV", out_max_id);
    if (fr != FR_OK) return fr;

    char latest_path[48] = {0};
    char best_y[16];
    fr = Sd_PickSubEntry("0:/LOGS", 1U, 1U, 4U, NULL, best_y, sizeof(best_y));
    if (fr != FR_OK) return fr;
    if (best_y[0] != '\0')
    {
        char y_path[28];
        snprintf(y_path, sizeof(y_path), "0:/LOGS/%.4s", best_y);
        char best_m[16];
        fr = Sd_PickSubEntry(y_path, 1U, 1U, 2U, NULL, best_m, sizeof(best_m));
        if (fr != FR_OK) return fr;
        if (best_m[0] != '\0')
        {
            char m_path[34];
            snprintf(m_path, sizeof(m_path), "%s/%.2s", y_path, best_m);
            char best_d[16];
            fr = Sd_PickSubEntry(m_path, 0U, 1U, 2U, ".CSV", best_d, sizeof(best_d));
            if (fr != FR_OK) return fr;
            if (best_d[0] != '\0')
            {
                snprintf(latest_path, sizeof(latest_path), "%s/%.6s", m_path, best_d);
                fr = Sd_RepairAndFindMaxId(latest_path, out_max_id);
                if (fr != FR_OK) return fr;
            }
        }
    }

    /* 若曾发生 RTC 回拨，额外扫描当前东八区今日及昨日 CSV，避免只扫最大日期漏修当前文件坏尾。 */
    uint32_t now_utc = 0U;
    if (GatewayRtc_GetUtc(&now_utc))
    {
        uint32_t cn_sec = now_utc + 8UL * 3600UL;
        uint32_t targets[2] = {cn_sec, cn_sec >= 86400UL ? (cn_sec - 86400UL) : cn_sec};
        for (uint8_t i = 0U; i < 2U; ++i)
        {
            GatewayDateTime dt;
            GatewayRtc_UtcToDateTime(targets[i], &dt);
            char cur_path[40];
            snprintf(cur_path, sizeof(cur_path), "0:/LOGS/%04u/%02u/%02u.CSV",
                     (unsigned int)(dt.year % 10000U),
                     (unsigned int)(dt.month % 100U),
                     (unsigned int)(dt.day % 100U));
            if (strcmp(cur_path, latest_path) != 0)
            {
                fr = Sd_RepairAndFindMaxId(cur_path, out_max_id);
                if (fr != FR_OK) return fr;
            }
        }
    }
    return FR_OK;
}

static FRESULT Sd_EnsureDirectoryTree(const char *file_path)
{
    /* 创建 0:/LOGS、0:/LOGS/YYYY(或UNSYNC) 与 0:/LOGS/YYYY/MM 三级目录。 */
    char tmp[40];
    snprintf(tmp, sizeof(tmp), "%s", file_path);
    for (char *p = tmp + 3; *p != '\0'; ++p)
    {
        if (*p == '/')
        {
            *p = '\0';
            FRESULT fr = f_mkdir(tmp);
            if (fr != FR_OK && fr != FR_EXIST)
            {
                return fr;
            }
            *p = '/';
        }
    }
    return FR_OK;
}

static void Sd_UpdateFreeSpace(void)
{
    DWORD fre_clust = 0U;
    FATFS *fs_ptr = NULL;
    if (f_getfree("0:", &fre_clust, &fs_ptr) == FR_OK && fs_ptr != NULL && fs_ptr->n_fatent > 2U)
    {
        uint64_t total_sec = (uint64_t)(fs_ptr->n_fatent - 2U) * (uint64_t)fs_ptr->csize;
        uint64_t free_sec = (uint64_t)fre_clust * (uint64_t)fs_ptr->csize;
        sd_total_mb = (uint32_t)(total_sec / 2048ULL);
        sd_free_mb = (uint32_t)(free_sec / 2048ULL);
    }
}

static FRESULT Sd_CleanupOldestIfLowSpace(const char *active_path)
{
    Sd_UpdateFreeSpace();
    if (sd_total_mb == 0U || (uint64_t)sd_free_mb * 10ULL >= (uint64_t)sd_total_mb)
    {
        return FR_OK;
    }

    for (uint8_t round = 0U; round < 4U; ++round)
    {
        char old_y[16];
        FRESULT fr = Sd_PickSubEntry("0:/LOGS", 1U, 0U, 4U, NULL, old_y, sizeof(old_y));
        if (fr != FR_OK || old_y[0] == '\0') return fr;

        char y_path[28];
        snprintf(y_path, sizeof(y_path), "0:/LOGS/%.4s", old_y);
        char old_m[16];
        fr = Sd_PickSubEntry(y_path, 1U, 0U, 2U, NULL, old_m, sizeof(old_m));
        if (fr != FR_OK) return fr;
        if (old_m[0] == '\0')
        {
            (void)f_unlink(y_path);
            continue;
        }

        char m_path[34];
        snprintf(m_path, sizeof(m_path), "%s/%.2s", y_path, old_m);
        char old_d[16];
        fr = Sd_PickSubEntry(m_path, 0U, 0U, 2U, ".CSV", old_d, sizeof(old_d));
        if (fr != FR_OK) return fr;
        if (old_d[0] == '\0')
        {
            (void)f_unlink(m_path);
            continue;
        }

        char target[48];
        snprintf(target, sizeof(target), "%s/%.6s", m_path, old_d);
        if (active_path != NULL && strcmp(target, active_path) == 0)
        {
            break;
        }
        fr = f_unlink(target);
        if (fr != FR_OK) return fr;

        Sd_UpdateFreeSpace();
        if ((uint64_t)sd_free_mb * 10ULL >= (uint64_t)sd_total_mb)
        {
            break;
        }
    }
    return FR_OK;
}

static FRESULT Sd_FlushBatch(uint16_t *batch_count)
{
    if (*batch_count == 0U)
    {
        return FR_OK;
    }

    FRESULT fr = Sd_EnsureDirectoryTree(sd_batch_path);
    if (fr != FR_OK) return fr;

    /* 首次向新路径追加前惰性扫描并修剪可能存在的断电半截行。 */
    if (strcmp(sd_verified_path, sd_batch_path) != 0)
    {
        uint32_t file_max = 0U;
        fr = Sd_RepairAndFindMaxId(sd_batch_path, &file_max);
        if (fr != FR_OK) return fr;
        snprintf(sd_verified_path, sizeof(sd_verified_path), "%s", sd_batch_path);
    }

    fr = f_open(&sd_fil, sd_batch_path, FA_OPEN_ALWAYS | FA_WRITE);
    if (fr != FR_OK) return fr;

    FSIZE_t cur_size = f_size(&sd_fil);
    fr = f_lseek(&sd_fil, cur_size);
    if (fr != FR_OK)
    {
        (void)f_close(&sd_fil);
        return fr;
    }

    size_t buf_pos = 0U;
    if (cur_size == 0U)
    {
        static const char hdr[] = "id,utc,tv,qual,hum_x10,temp_x10,relay,q_drop,c_drop,replay,crc32\r\n";
        memcpy(sd_write_buf, hdr, sizeof(hdr) - 1U);
        buf_pos = sizeof(hdr) - 1U;
    }

    for (uint16_t i = 0U; i < *batch_count; ++i)
    {
        const FlashLogRecord *r = &sd_batch[i];
        char body[SD_LINE_MAX_LEN];
        int blen = snprintf(body, sizeof(body),
            "%lu,%lu,%u,%u,%d,%d,%d,%lu,%lu,%u",
            (unsigned long)r->id,
            (unsigned long)r->sample.unix_time,
            (unsigned int)r->sample.time_valid,
            (unsigned int)r->sample.quality,
            (int)r->sample.hum_x10,
            (int)r->sample.temp_x10,
            (int)r->sample.relay,
            (unsigned long)r->sample.queue_dropped,
            (unsigned long)r->cache_dropped,
            (unsigned int)r->recovered);
        if (blen <= 0 || (size_t)blen >= sizeof(body))
        {
            (void)f_close(&sd_fil);
            return FR_INT_ERR;
        }
        uint32_t line_crc = Ota_Crc32(body, (size_t)blen);
        if (buf_pos + (size_t)blen + 16U >= sizeof(sd_write_buf))
        {
            (void)f_close(&sd_fil);
            return FR_INT_ERR;
        }
        int total_line = snprintf(sd_write_buf + buf_pos, sizeof(sd_write_buf) - buf_pos,
                                  "%s,%08lX\r\n", body, (unsigned long)line_crc);
        if (total_line <= 0)
        {
            (void)f_close(&sd_fil);
            return FR_INT_ERR;
        }
        buf_pos += (size_t)total_line;
    }

    UINT bw = 0U;
    fr = f_write(&sd_fil, sd_write_buf, (UINT)buf_pos, &bw);
    if (fr == FR_OK && bw != (UINT)buf_pos)
    {
        fr = FR_DISK_ERR;
    }
    if (fr == FR_OK)
    {
        fr = f_sync(&sd_fil);
    }
    FRESULT cfr = f_close(&sd_fil);
    if (fr == FR_OK) fr = cfr;
    if (fr != FR_OK)
    {
        return fr;
    }

    uint32_t last_id = sd_batch[*batch_count - 1U].id;
    *batch_count = 0U;
    Sd_SetSharedState(SD_STATE_ONLINE, last_id);
    GatewayRtc_SetLastSdSeq(last_id);
    Sd_PostReport(SD_EVT_ARCHIVED, last_id, sd_mount_gen);
    return FR_OK;
}

static void Sd_HandleMediaFault(GatewaySdState err_state)
{
    (void)f_close(&sd_fil);
    (void)f_mount(NULL, "0:", 0U);
    SdDisk_HardwareDeInit();
    sd_mounted = 0U;
    sd_verified_path[0] = '\0';
    if (err_state == SD_STATE_IO_ERROR)
    {
        ++sd_io_errors;
    }
    Sd_SetSharedState(err_state, sd_archived_id);
    Sd_PostReport(SD_EVT_OFFLINE, 0U, sd_mount_gen);
}

static void SdTask_Run(void *argument)
{
    (void)argument;
    uint16_t batch_count = 0U;
    uint32_t batch_first_ms = 0U;
    uint32_t batch_counter = 0U;
    uint8_t has_staged = 0U;
    FlashLogRecord staged_rec = {0};

    for (;;)
    {
        if (!GatewayClock_IsSdio48MHzReady())
        {
            Sd_SetSharedState(SD_STATE_CLK_FAIL, sd_archived_id);
            Sd_PostReport(SD_EVT_OFFLINE, 0U, sd_mount_gen);
            osDelay(SD_RETRY_INTERVAL_MS);
            continue;
        }

        if (!sd_mounted)
        {
            batch_count = 0U;
            has_staged = 0U;
            sd_verified_path[0] = '\0';
            FlashLogRecord discard;
            while (osMessageQueueGet(sd_feed_queue, &discard, NULL, 0U) == osOK) {}

            FRESULT fr = f_mount(&sd_fs, "0:", 1U);
            if (fr != FR_OK)
            {
                Sd_HandleMediaFault(fr == FR_NOT_READY ? SD_STATE_NO_CARD : SD_STATE_IO_ERROR);
                osDelay(SD_RETRY_INTERVAL_MS);
                continue;
            }

            uint32_t max_id = 0U;
            fr = Sd_ScanAndRepairStartup(&max_id);
            if (fr != FR_OK)
            {
                Sd_HandleMediaFault(SD_STATE_IO_ERROR);
                osDelay(SD_RETRY_INTERVAL_MS);
                continue;
            }

            (void)Sd_CleanupOldestIfLowSpace(NULL);
            if (++sd_mount_gen == 0U)
            {
                ++sd_mount_gen;
            }
            sd_mounted = 1U;
            Sd_SetSharedState(SD_STATE_ONLINE, max_id);
            GatewayRtc_SetLastSdSeq(max_id);
            Sd_PostReport(SD_EVT_ONLINE, max_id, sd_mount_gen);
        }

        if (!has_staged)
        {
            uint32_t wait_ms = 500U;
            if (batch_count > 0U)
            {
                uint32_t elapsed = osKernelGetTickCount() - batch_first_ms;
                wait_ms = elapsed < SD_FLUSH_INTERVAL_MS ? (SD_FLUSH_INTERVAL_MS - elapsed) : 0U;
                if (wait_ms > 500U) wait_ms = 500U;
            }
            if (osMessageQueueGet(sd_feed_queue, &staged_rec, NULL, wait_ms) == osOK)
            {
                has_staged = 1U;
            }
        }

        uint8_t need_flush = 0U;
        if (has_staged)
        {
            char next_path[40];
            Sd_BuildCsvPath(&staged_rec, next_path, sizeof(next_path));
            if (batch_count == 0U)
            {
                snprintf(sd_batch_path, sizeof(sd_batch_path), "%s", next_path);
                batch_first_ms = osKernelGetTickCount();
            }
            if (strcmp(sd_batch_path, next_path) == 0 && batch_count < SD_BATCH_CAPACITY)
            {
                sd_batch[batch_count++] = staged_rec;
                has_staged = 0U;
            }
            else
            {
                /* 路径变化（跨日/校时）或批次已满：先落盘旧批次再接新记录。 */
                need_flush = 1U;
            }
        }

        if (batch_count > 0U)
        {
            uint32_t elapsed = osKernelGetTickCount() - batch_first_ms;
            if (batch_count >= SD_BATCH_CAPACITY ||
                elapsed >= SD_FLUSH_INTERVAL_MS ||
                sd_high_water_hint != 0U)
            {
                need_flush = 1U;
            }
        }

        if (need_flush && batch_count > 0U)
        {
            FRESULT fr = Sd_FlushBatch(&batch_count);
            if (fr != FR_OK)
            {
                Sd_HandleMediaFault(SD_STATE_IO_ERROR);
                osDelay(SD_RETRY_INTERVAL_MS);
                continue;
            }
            ++batch_counter;
            if ((batch_counter % 64U) == 1U)
            {
                (void)Sd_CleanupOldestIfLowSpace(sd_batch_path);
            }
        }
    }
}

uint8_t GatewaySd_Start(void)
{
    static const osMessageQueueAttr_t feed_attr = {.name = "sdFeedQ"};
    static const osMessageQueueAttr_t rep_attr = {.name = "sdRepQ"};
    static const osThreadAttr_t task_attr = {
        .name = "sdTask",
        .stack_size = 4096U,
        .priority = osPriorityBelowNormal,
    };

    sd_feed_queue = osMessageQueueNew(SD_FEED_QUEUE_DEPTH, sizeof(FlashLogRecord), &feed_attr);
    sd_report_queue = osMessageQueueNew(SD_REP_QUEUE_DEPTH, sizeof(SdSyncReport), &rep_attr);
    if (sd_feed_queue == NULL || sd_report_queue == NULL)
    {
        return 0U;
    }

    sd_task_handle = osThreadNew(SdTask_Run, NULL, &task_attr);
    return sd_task_handle != NULL ? 1U : 0U;
}

void GatewaySd_PollFromNetTask(void)
{
    if (sd_report_queue == NULL || sd_feed_queue == NULL)
    {
        return;
    }

    SdSyncReport rep;
    while (osMessageQueueGet(sd_report_queue, &rep, NULL, 0U) == osOK)
    {
        if (rep.type == SD_EVT_ONLINE)
        {
            uint32_t newest = FlashLog_GetNewestId();
            net_sd_gen = rep.gen;
            net_sd_online = 1U;
            /* 空 NOR (newest==0)、空卡 (rep.id==0) 或旧卡高 ID 超前时一律从 0 起同步，严禁误跳号。 */
            if (newest == 0U || rep.id == 0U || (int32_t)(newest - rep.id) < 0)
            {
                net_fed_id = 0U;
            }
            else
            {
                net_fed_id = rep.id;
            }
            FlashLog_SetSdState(FLASH_SD_ONLINE, net_fed_id, 1U);
        }
        else if (rep.type == SD_EVT_ARCHIVED)
        {
            if (net_sd_online && rep.gen == net_sd_gen)
            {
                FlashLog_SetSdState(FLASH_SD_ONLINE, rep.id, 0U);
            }
        }
        else if (rep.type == SD_EVT_OFFLINE)
        {
            if (rep.gen == net_sd_gen || !net_sd_online)
            {
                net_sd_online = 0U;
                FlashLog_SetSdState(FLASH_SD_OFFLINE, 0U, 0U);
            }
        }
    }

    sd_high_water_hint = FlashLog_IsHighWater();
    if (!net_sd_online)
    {
        return;
    }

    for (uint8_t i = 0U; i < 2U; ++i)
    {
        if (osMessageQueueGetSpace(sd_feed_queue) == 0U)
        {
            break;
        }
        FlashLogRecord rec;
        if (FlashLog_ReadNextForSd(net_fed_id, &rec) != FLASH_LOG_READ_READY)
        {
            break;
        }
        if (osMessageQueuePut(sd_feed_queue, &rec, 0U, 0U) == osOK)
        {
            net_fed_id = rec.id;
        }
        else
        {
            break;
        }
    }
}

GatewaySdSnapshot GatewaySd_GetSnapshot(void)
{
    int32_t lock = osKernelLock();
    GatewaySdSnapshot snap = {
        .state = sd_state,
        .clock_ok = GatewayClock_IsSdio48MHzReady(),
        .archived_id = sd_archived_id,
        .truncations = sd_truncations,
        .io_errors = sd_io_errors,
        .free_mb = sd_free_mb,
        .total_mb = sd_total_mb
    };
    osKernelRestoreLock(lock);

    snap.sd_pending = FlashLog_GetSdPendingCount();
    snap.sd_gap_count = FlashLog_GetSdGapCount();
    return snap;
}

const char *GatewaySd_StateName(GatewaySdState state)
{
    switch (state)
    {
        case SD_STATE_PROBING:  return "PROBING";
        case SD_STATE_ONLINE:   return "OK";
        case SD_STATE_NO_CARD:  return "NO_CARD";
        case SD_STATE_CLK_FAIL: return "CLK_FAIL";
        case SD_STATE_IO_ERROR: return "IO_ERR";
        default:                return "UNKNOWN";
    }
}

uint32_t GatewaySd_GetStackSpace(void)
{
    return sd_task_handle != NULL ? osThreadGetStackSpace(sd_task_handle) : 0U;
}
