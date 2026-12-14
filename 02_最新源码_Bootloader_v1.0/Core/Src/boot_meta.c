#include "boot_meta.h"
#include "boot_flash.h"
#include "main.h"
#include <string.h>

static uint8_t SlotIsErased(uint32_t addr)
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

uint8_t BootMeta_Load(OtaMeta *out)
{
    if (out == NULL)
    {
        return 0U;
    }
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

uint8_t BootMeta_Save(const OtaMeta *meta)
{
    if (meta == NULL)
    {
        return 0U;
    }
    OtaMeta prev;
    uint32_t next_seq = 1U;
    if (BootMeta_Load(&prev))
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
        if (SlotIsErased(addr))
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
        BootFlash_FeedWatchdog();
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

    if (!ok)
    {
        return 0U;
    }
    return memcmp((const void *)target_addr, &copy, sizeof(copy)) == 0 ? 1U : 0U;
}
