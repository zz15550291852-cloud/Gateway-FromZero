#include "gateway_ota.h"
#include "gateway_config.h"
#include "ota_shared.h"
#include "flash_log.h"
#include "w5500.h"
#include "gateway_mqtt.h"
#include "gateway_watchdog.h"
#include "sample_task.h"
#include "uart_log.h"
#include "main.h"
#include "cmsis_os.h"
#include <stdio.h>
#include <string.h>

extern uint8_t _app_image_end;

#define OTA_TRIAL_CONFIRM_MS 15000U
#define OTA_CRASH_DELAY_MS    3500U
#define OTA_TCP_TIMEOUT_MS    2500U
#define OTA_MAX_CHUNK_RETRIES 8U

/* 所有大缓冲均放在静态 BSS 区，严禁占用 netTask (3072B) 局部栈。 */
static uint8_t ota_rx_buf[sizeof(OtaChunkHeader) + OTA_NET_CHUNK_SIZE];
static uint8_t ota_verify_buf[256U];
static uint8_t ota_stream_stash[32U];
static uint16_t ota_stash_len;

static volatile uint8_t ota_pending_request;
static volatile uint16_t ota_target_port = OTA_NET_DEFAULT_PORT;
static uint32_t ota_boot_tick;
static OtaMeta ota_cached_meta;
static uint8_t ota_meta_valid;

static uint32_t App_CurrentVersion(void)
{
    return OTA_MAKE_VERSION(GATEWAY_APP_VERSION_MAJOR,
                            GATEWAY_APP_VERSION_MINOR,
                            GATEWAY_APP_VERSION_PATCH);
}

static uint32_t App_CalcInternalCrc32(uint32_t addr, uint32_t len)
{
    return Ota_Crc32((const void *)addr, len);
}

static uint8_t AppMeta_SlotIsErased(uint32_t addr)
{
    const uint32_t *words = (const uint32_t *)addr;
    for (uint32_t i = 0U; i < OTA_META_SLOT_SIZE / 4U; ++i)
    {
        if (words[i] != 0xFFFFFFFFUL)
        {
            return 0U;
        }
    }
    return 1U;
}

static uint8_t AppMeta_Load(OtaMeta *out)
{
    for (int32_t idx = (int32_t)OTA_META_SLOTS - 1; idx >= 0; --idx)
    {
        uint32_t addr = OTA_META_ADDR + (uint32_t)idx * OTA_META_SLOT_SIZE;
        OtaMeta cand;
        memcpy(&cand, (const void *)addr, sizeof(cand));
        if (cand.magic == OTA_META_MAGIC && cand.meta_crc32 == Ota_MetaCalcCrc(&cand))
        {
            *out = cand;
            return 1U;
        }
    }
    return 0U;
}

static uint8_t AppMeta_Save(const OtaMeta *meta)
{
    OtaMeta prev;
    uint32_t next_seq = 1U;
    if (AppMeta_Load(&prev))
    {
        next_seq = prev.seq + 1U;
    }

    OtaMeta copy = *meta;
    copy.magic = OTA_META_MAGIC;
    copy.seq = next_seq;
    copy.reserved = 0U;
    copy.meta_crc32 = Ota_MetaCalcCrc(&copy);

    uint32_t target_addr = 0U;
    for (uint32_t idx = 0U; idx < OTA_META_SLOTS; ++idx)
    {
        uint32_t addr = OTA_META_ADDR + idx * OTA_META_SLOT_SIZE;
        if (AppMeta_SlotIsErased(addr))
        {
            target_addr = addr;
            break;
        }
    }

    if (HAL_FLASH_Unlock() != HAL_OK)
    {
        return 0U;
    }
    __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_EOP | FLASH_FLAG_OPERR | FLASH_FLAG_WRPERR |
                           FLASH_FLAG_PGAERR | FLASH_FLAG_PGPERR | FLASH_FLAG_PGSERR);

    if (target_addr == 0U)
    {
        FLASH_EraseInitTypeDef erase = {0};
        erase.TypeErase = FLASH_TYPEERASE_SECTORS;
        erase.Banks = FLASH_BANK_1;
        erase.Sector = FLASH_SECTOR_3;
        erase.NbSectors = 1U;
        erase.VoltageRange = FLASH_VOLTAGE_RANGE_3;
        uint32_t sector_error = 0U;
        if (HAL_FLASHEx_Erase(&erase, &sector_error) != HAL_OK || sector_error != 0xFFFFFFFFUL)
        {
            HAL_FLASH_Lock();
            return 0U;
        }
        target_addr = OTA_META_ADDR;
    }

    const uint32_t *words = (const uint32_t *)&copy;
    uint8_t ok = 1U;
    for (uint32_t i = 0U; i < OTA_META_SLOT_SIZE / 4U; ++i)
    {
        if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, target_addr + i * 4U, words[i]) != HAL_OK)
        {
            ok = 0U;
            break;
        }
    }
    HAL_FLASH_Lock();

    if (!ok || memcmp((const void *)target_addr, &copy, sizeof(copy)) != 0)
    {
        return 0U;
    }
    ota_cached_meta = copy;
    ota_meta_valid = 1U;
    return 1U;
}

void GatewayOta_Init(void)
{
    ota_boot_tick = HAL_GetTick();
    ota_meta_valid = AppMeta_Load(&ota_cached_meta);

    if (!ota_meta_valid)
    {
        uint32_t app_end = (uint32_t)(uintptr_t)&_app_image_end;
        uint32_t image_size = (app_end > OTA_APP_ADDR) ? (app_end - OTA_APP_ADDR) : 0U;
        if (image_size >= OTA_MIN_IMAGE_SIZE && image_size <= OTA_APP_MAX_SIZE)
        {
            OtaMeta init_meta = {0};
            init_meta.state = OTA_STATE_CONFIRMED;
            init_meta.active_size = image_size;
            init_meta.active_crc32 = App_CalcInternalCrc32(OTA_APP_ADDR, image_size);
            init_meta.active_version = App_CurrentVersion();
            (void)AppMeta_Save(&init_meta);
        }
    }

    char msg[128];
    uint32_t ver = App_CurrentVersion();
    int len = snprintf(msg, sizeof(msg),
        "APP fw=%lu.%lu.%lu ota=%s attempts=%lu err=%lu\r\n",
        (unsigned long)OTA_VER_MAJOR(ver),
        (unsigned long)OTA_VER_MINOR(ver),
        (unsigned long)OTA_VER_PATCH(ver),
        ota_meta_valid ? Ota_StateName(ota_cached_meta.state) : "NONE",
        ota_meta_valid ? (unsigned long)ota_cached_meta.boot_attempts : 0UL,
        ota_meta_valid ? (unsigned long)ota_cached_meta.last_error : 0UL);
    if (len > 0 && len < (int)sizeof(msg))
    {
        Log_Transmit((const uint8_t *)msg, (uint16_t)len, 100U);
    }
}

void GatewayOta_PollConfirm(uint8_t network_ready)
{
    if (!ota_meta_valid || ota_cached_meta.state != OTA_STATE_TRIAL_BOOT)
    {
        return;
    }

    uint32_t elapsed = HAL_GetTick() - ota_boot_tick;
#if GATEWAY_OTA_SIMULATE_CRASH
    (void)network_ready;
    if (elapsed >= OTA_CRASH_DELAY_MS)
    {
        static const uint8_t crash_msg[] = "[OTA] Simulating crash for rollback verification!\r\n";
        Log_Transmit(crash_msg, sizeof(crash_msg) - 1U, 100U);
        osDelay(50U);
        NVIC_SystemReset();
    }
#else
    if (elapsed >= OTA_TRIAL_CONFIRM_MS && network_ready && Sample_GetStatus().sampled)
    {
        OtaMeta next = ota_cached_meta;
        next.state = OTA_STATE_CONFIRMED;
        next.boot_attempts = 0U;
        next.last_error = OTA_ERR_NONE;
        if (AppMeta_Save(&next))
        {
            char msg[96];
            uint32_t ver = App_CurrentVersion();
            int len = snprintf(msg, sizeof(msg),
                "[OTA] Trial confirmed! fw=%lu.%lu.%lu is now permanent\r\n",
                (unsigned long)OTA_VER_MAJOR(ver),
                (unsigned long)OTA_VER_MINOR(ver),
                (unsigned long)OTA_VER_PATCH(ver));
            if (len > 0 && len < (int)sizeof(msg))
            {
                Log_Transmit((const uint8_t *)msg, (uint16_t)len, 100U);
            }
        }
    }
#endif
}

uint8_t GatewayOta_Request(uint16_t port)
{
    if (port == 0U)
    {
        port = OTA_NET_DEFAULT_PORT;
    }
    ota_target_port = port;
    ota_pending_request = 1U;
    return 1U;
}

uint16_t GatewayOta_FormatVersion(char *reply, size_t capacity)
{
    uint32_t ver = App_CurrentVersion();
    const char *state = ota_meta_valid ? Ota_StateName(ota_cached_meta.state) : "NONE";
    uint32_t attempts = ota_meta_valid ? ota_cached_meta.boot_attempts : 0UL;
    uint32_t err = ota_meta_valid ? ota_cached_meta.last_error : 0UL;
    int len = snprintf(reply, capacity,
        "VERSION fw=%lu.%lu.%lu ota=%s attempts=%lu err=%lu\r\n",
        (unsigned long)OTA_VER_MAJOR(ver),
        (unsigned long)OTA_VER_MINOR(ver),
        (unsigned long)OTA_VER_PATCH(ver),
        state, (unsigned long)attempts, (unsigned long)err);
    return (len > 0 && (size_t)len < capacity) ? (uint16_t)len : 0U;
}

static uint8_t Ota_TcpRecvExact(uint8_t *dst, uint16_t expected, uint32_t timeout_ms)
{
    uint16_t got = 0U;
    if (ota_stash_len > 0U)
    {
        uint16_t take = (ota_stash_len > expected) ? expected : ota_stash_len;
        memcpy(dst, ota_stream_stash, take);
        got += take;
        if (take < ota_stash_len)
        {
            memmove(ota_stream_stash, ota_stream_stash + take, ota_stash_len - take);
        }
        ota_stash_len = (uint16_t)(ota_stash_len - take);
    }

    uint32_t start = HAL_GetTick();
    while (got < expected)
    {
        Watchdog_ReportNetwork();
        uint8_t chunk[32];
        uint16_t count = 0U;
        if (!W5500_TCPReadBytes(chunk, &count))
        {
            return 0U;
        }
        if (count > 0U)
        {
            uint16_t need = (uint16_t)(expected - got);
            uint16_t copy_len = (count > need) ? need : count;
            memcpy(dst + got, chunk, copy_len);
            got = (uint16_t)(got + copy_len);
            if (count > copy_len)
            {
                uint16_t extra = (uint16_t)(count - copy_len);
                if ((uint16_t)(ota_stash_len + extra) <= sizeof(ota_stream_stash))
                {
                    memcpy(ota_stream_stash + ota_stash_len, chunk + copy_len, extra);
                    ota_stash_len = (uint16_t)(ota_stash_len + extra);
                }
            }
            start = HAL_GetTick();
        }
        else
        {
            if (!W5500_CheckConnection())
            {
                return 0U;
            }
            if ((uint32_t)(HAL_GetTick() - start) >= timeout_ms)
            {
                return 0U;
            }
            osDelay(2U);
        }
    }
    return 1U;
}

static uint8_t Ota_WriteSlotAChunk(uint32_t offset, const uint8_t *data, uint16_t len)
{
    if ((offset & 0xFFFU) == 0U)
    {
        if (!FlashOta_EraseSector4K(OTA_EXT_SLOT_A_ADDR + offset))
        {
            return 0U;
        }
    }
    uint16_t pos = 0U;
    while (pos < len)
    {
        uint16_t page_len = (uint16_t)((len - pos) > 256U ? 256U : (len - pos));
        if (!FlashOta_WritePage(OTA_EXT_SLOT_A_ADDR + offset + pos, data + pos, page_len))
        {
            return 0U;
        }
        pos = (uint16_t)(pos + page_len);
    }
    return 1U;
}

static uint8_t Ota_VerifySlotAImage(uint32_t size, uint32_t expected_crc)
{
    uint32_t crc = Ota_Crc32Begin();
    uint32_t offset = 0U;
    uint32_t vec[2] = {0};

    while (offset < size)
    {
        Watchdog_ReportNetwork();
        uint16_t chunk = (uint16_t)((size - offset) > sizeof(ota_verify_buf)
                                        ? sizeof(ota_verify_buf)
                                        : (size - offset));
        if (!FlashOta_Read(OTA_EXT_SLOT_A_ADDR + offset, ota_verify_buf, chunk))
        {
            return 0U;
        }
        if (offset == 0U && chunk >= 8U)
        {
            memcpy(vec, ota_verify_buf, sizeof(vec));
        }
        crc = Ota_Crc32Update(crc, ota_verify_buf, chunk);
        offset += chunk;
    }
    if (Ota_Crc32End(crc) != expected_crc)
    {
        return 0U;
    }
    return Ota_IsVectorTableValid(vec[0], vec[1]);
}

static void Ota_SendControlTag(uint32_t magic)
{
    (void)W5500_TCPSend((const uint8_t *)&magic, sizeof(magic));
}

static void Ota_ReportStatus(const char *status_line)
{
    Log_Transmit((const uint8_t *)status_line, (uint16_t)strlen(status_line), 100U);
    W5500_SelectSocket(1U);
    (void)MQTT_PublishStatus(status_line);
    W5500_SelectSocket(0U);
}

static const char *Ota_ConnectAndReadHeader(uint16_t port, OtaNetHeader *out_hdr)
{
    ota_stash_len = 0U;
    W5500_SelectSocket(0U);
    W5500_TCPClose();
    osDelay(40U);
    Watchdog_ReportNetwork();

    if (!W5500_TCPConnect(port))
    {
        return "tcp_connect_failed";
    }

    uint32_t req_magic = OTA_NET_MAGIC_REQ;
    if (!W5500_TCPSend((const uint8_t *)&req_magic, sizeof(req_magic)))
    {
        return "req_send_failed";
    }

    if (!Ota_TcpRecvExact((uint8_t *)out_hdr, sizeof(*out_hdr), OTA_TCP_TIMEOUT_MS))
    {
        return "hdr_timeout";
    }
    if (out_hdr->magic != OTA_NET_MAGIC_HDR ||
        out_hdr->header_crc32 != Ota_Crc32(out_hdr, offsetof(OtaNetHeader, header_crc32)) ||
        out_hdr->chunk_size != OTA_NET_CHUNK_SIZE ||
        out_hdr->image_size < OTA_MIN_IMAGE_SIZE ||
        out_hdr->image_size > OTA_APP_MAX_SIZE)
    {
        return "hdr_invalid";
    }
    return NULL;
}

void GatewayOta_Service(uint8_t network_ready)
{
    if (!ota_pending_request || !network_ready || FlashLog_IsBusy())
    {
        return;
    }
    ota_pending_request = 0U;
    uint16_t port = ota_target_port;

    OtaNetHeader hdr = {0};
    const char *fail_reason = Ota_ConnectAndReadHeader(port, &hdr);
    if (fail_reason != NULL)
    {
        goto finish;
    }

    {
        char start_log[96];
        int n = snprintf(start_log, sizeof(start_log),
            "[OTA] Downloading v%lu.%lu.%lu size=%lu crc=0x%08lX\r\n",
            (unsigned long)OTA_VER_MAJOR(hdr.version),
            (unsigned long)OTA_VER_MINOR(hdr.version),
            (unsigned long)OTA_VER_PATCH(hdr.version),
            (unsigned long)hdr.image_size,
            (unsigned long)hdr.image_crc32);
        if (n > 0 && n < (int)sizeof(start_log))
        {
            Log_Transmit((const uint8_t *)start_log, (uint16_t)n, 100U);
        }
    }

    uint32_t offset = 0U;
    uint32_t dbg_magic = 0U;
    uint32_t dbg_off = 0U;
    uint32_t dbg_calc = 0U;
    uint32_t dbg_exp = 0U;
    uint8_t dbg_step = 0U;
    uint8_t dbg_steps[8] = {0};
    uint16_t retry_cnt[5] = {0};
    uint8_t reconnect_left = 5U;
    while (offset < hdr.image_size)
    {
        uint32_t remain = hdr.image_size - offset;
        uint16_t chunk_len = (uint16_t)(remain > OTA_NET_CHUNK_SIZE ? OTA_NET_CHUNK_SIZE : remain);
        uint8_t chunk_ok = 0U;

        for (uint8_t retry = 0U; retry < OTA_MAX_CHUNK_RETRIES; ++retry)
        {
            Watchdog_ReportNetwork();
            ota_stash_len = 0U;
            OtaChunkReq req = {
                .magic = OTA_NET_MAGIC_GET,
                .offset = offset,
                .length = chunk_len
            };
            uint8_t need_resync = 0U;
            if (!W5500_TCPSend((const uint8_t *)&req, sizeof(req)))
            {
                dbg_step = 1U;
                dbg_steps[retry] = 1U;
                ++retry_cnt[1];
                need_resync = 1U;
            }
            else if (!Ota_TcpRecvExact(ota_rx_buf, (uint16_t)(sizeof(OtaChunkHeader) + chunk_len), OTA_TCP_TIMEOUT_MS))
            {
                dbg_step = 2U;
                dbg_steps[retry] = 2U;
                ++retry_cnt[2];
                need_resync = 1U;
            }
            else
            {
                OtaChunkHeader ch_hdr;
                memcpy(&ch_hdr, ota_rx_buf, sizeof(ch_hdr));
                dbg_magic = ch_hdr.magic;
                dbg_off = ch_hdr.offset;
                dbg_exp = ch_hdr.chunk_crc32;
                if (ch_hdr.magic != OTA_NET_MAGIC_DATA || ch_hdr.offset != offset)
                {
                    dbg_step = 3U;
                    dbg_steps[retry] = 3U;
                    ++retry_cnt[3];
                    need_resync = 1U;
                }
                else
                {
                    uint32_t calc_crc = Ota_Crc32(ota_rx_buf + sizeof(ch_hdr), chunk_len);
                    dbg_calc = calc_crc;
                    if (calc_crc != ch_hdr.chunk_crc32)
                    {
                        dbg_step = 4U;
                        dbg_steps[retry] = 4U;
                        ++retry_cnt[4];
                        continue;
                    }
                    chunk_ok = 1U;
                    break;
                }
            }

            if (need_resync)
            {
                if (reconnect_left == 0U)
                {
                    break;
                }
                --reconnect_left;
                OtaNetHeader re_hdr = {0};
                if (Ota_ConnectAndReadHeader(port, &re_hdr) != NULL ||
                    re_hdr.image_size != hdr.image_size ||
                    re_hdr.image_crc32 != hdr.image_crc32)
                {
                    break;
                }
            }
        }
        if (!chunk_ok)
        {
            char dbg_msg[160];
            int n = snprintf(dbg_msg, sizeof(dbg_msg),
                "OTA DBG s=[%u,%u,%u,%u,%u,%u,%u,%u] cnt=[%u,%u,%u,%u] off=%lu got=%lu mag=0x%08lX\r\n",
                (unsigned int)dbg_steps[0], (unsigned int)dbg_steps[1],
                (unsigned int)dbg_steps[2], (unsigned int)dbg_steps[3],
                (unsigned int)dbg_steps[4], (unsigned int)dbg_steps[5],
                (unsigned int)dbg_steps[6], (unsigned int)dbg_steps[7],
                (unsigned int)retry_cnt[1], (unsigned int)retry_cnt[2],
                (unsigned int)retry_cnt[3], (unsigned int)retry_cnt[4],
                (unsigned long)offset, (unsigned long)dbg_off, (unsigned long)dbg_magic);
            if (n > 0 && n < (int)sizeof(dbg_msg))
            {
                Ota_ReportStatus(dbg_msg);
            }
            (void)dbg_step; (void)dbg_calc; (void)dbg_exp;
            fail_reason = "chunk_transfer_failed";
            goto finish;
        }

        if (!Ota_WriteSlotAChunk(offset, ota_rx_buf + sizeof(OtaChunkHeader), chunk_len))
        {
            fail_reason = "ext_flash_write_failed";
            goto finish;
        }
        offset += chunk_len;
        osDelay(1U);
    }

    if (!Ota_VerifySlotAImage(hdr.image_size, hdr.image_crc32))
    {
        fail_reason = "slot_a_verify_failed";
        goto finish;
    }

    Ota_SendControlTag(OTA_NET_MAGIC_DONE);
    W5500_TCPClose();

    OtaMeta next = {0};
    if (ota_meta_valid)
    {
        next = ota_cached_meta;
    }
    else
    {
        uint32_t app_end = (uint32_t)(uintptr_t)&_app_image_end;
        uint32_t cur_size = (app_end > OTA_APP_ADDR) ? (app_end - OTA_APP_ADDR) : 0U;
        next.active_size = cur_size;
        next.active_crc32 = (cur_size >= OTA_MIN_IMAGE_SIZE && cur_size <= OTA_APP_MAX_SIZE)
                                ? App_CalcInternalCrc32(OTA_APP_ADDR, cur_size)
                                : 0U;
        next.active_version = App_CurrentVersion();
    }
    next.state = OTA_STATE_PENDING_COPY;
    next.boot_attempts = 0U;
    next.pending_size = hdr.image_size;
    next.pending_crc32 = hdr.image_crc32;
    next.pending_version = hdr.version;
    next.last_error = OTA_ERR_NONE;

    if (!AppMeta_Save(&next))
    {
        fail_reason = "meta_save_failed";
        goto finish_no_tcp_close;
    }

    {
        char ok_msg[128];
        int n = snprintf(ok_msg, sizeof(ok_msg),
            "OTA result=REBOOT version=%lu.%lu.%lu size=%lu retries=[%u,%u,%u,%u]\r\n",
            (unsigned long)OTA_VER_MAJOR(hdr.version),
            (unsigned long)OTA_VER_MINOR(hdr.version),
            (unsigned long)OTA_VER_PATCH(hdr.version),
            (unsigned long)hdr.image_size,
            (unsigned int)retry_cnt[1], (unsigned int)retry_cnt[2],
            (unsigned int)retry_cnt[3], (unsigned int)retry_cnt[4]);
        if (n > 0 && n < (int)sizeof(ok_msg))
        {
            Ota_ReportStatus(ok_msg);
        }
    }
    osDelay(250U);
    NVIC_SystemReset();

finish:
    Ota_SendControlTag(OTA_NET_MAGIC_FAIL);
    W5500_TCPClose();

finish_no_tcp_close:
    if (fail_reason != NULL)
    {
        char err_msg[96];
        int n = snprintf(err_msg, sizeof(err_msg), "OTA result=FAIL reason=%s\r\n", fail_reason);
        if (n > 0 && n < (int)sizeof(err_msg))
        {
            Ota_ReportStatus(err_msg);
        }
    }
}
