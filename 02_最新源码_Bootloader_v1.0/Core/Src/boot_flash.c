#include "boot_flash.h"
#include "ota_shared.h"
#include "main.h"
#include <string.h>

extern SPI_HandleTypeDef hspi1;

#define EXT_PAGE_SIZE      256U
#define EXT_SECTOR_SIZE    4096U

static uint8_t spi_tx_buf[4U + EXT_PAGE_SIZE];
static uint8_t spi_rx_buf[4U + EXT_PAGE_SIZE];
static uint8_t io_page_buf[EXT_PAGE_SIZE];
static uint8_t verify_page_buf[EXT_PAGE_SIZE];

void BootFlash_FeedWatchdog(void)
{
    IWDG->KR = 0x0000AAAAUL;
}

static HAL_StatusTypeDef ExtFlash_Exchange(const uint8_t *tx, uint8_t *rx, uint16_t size)
{
    HAL_GPIO_WritePin(W5500_CS_GPIO_Port, W5500_CS_Pin, GPIO_PIN_SET);
    HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_RESET);
    HAL_StatusTypeDef res = HAL_SPI_TransmitReceive(&hspi1, (uint8_t *)tx, rx, size, 200U);
    HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_SET);
    return res;
}

static uint8_t ExtFlash_ReadStatus(uint8_t *status)
{
    const uint8_t tx[2] = {0x05U, 0xFFU};
    uint8_t rx[2] = {0};
    if (ExtFlash_Exchange(tx, rx, 2U) != HAL_OK)
    {
        return 0U;
    }
    *status = rx[1];
    return 1U;
}

static uint8_t ExtFlash_WaitReady(uint32_t timeout_ms)
{
    uint32_t start = HAL_GetTick();
    uint8_t status = 0xFFU;
    do
    {
        BootFlash_FeedWatchdog();
        if (!ExtFlash_ReadStatus(&status))
        {
            return 0U;
        }
        if ((status & 0x01U) == 0U)
        {
            return 1U;
        }
        HAL_Delay(1U);
    } while ((uint32_t)(HAL_GetTick() - start) < timeout_ms);
    return 0U;
}

static uint8_t ExtFlash_WriteEnable(void)
{
    const uint8_t cmd = 0x06U;
    uint8_t dummy = 0U;
    uint8_t status = 0U;
    if (ExtFlash_Exchange(&cmd, &dummy, 1U) != HAL_OK)
    {
        return 0U;
    }
    if (!ExtFlash_ReadStatus(&status))
    {
        return 0U;
    }
    return (status & 0x03U) == 0x02U;
}

uint8_t BootFlash_Init(void)
{
    if (!ExtFlash_WaitReady(1000U))
    {
        return 0U;
    }
    const uint8_t rst_en = 0x66U;
    const uint8_t rst = 0x99U;
    uint8_t dummy = 0U;
    if (ExtFlash_Exchange(&rst_en, &dummy, 1U) != HAL_OK ||
        ExtFlash_Exchange(&rst, &dummy, 1U) != HAL_OK)
    {
        return 0U;
    }
    HAL_Delay(2U);

    const uint8_t id_tx[4] = {0x9FU, 0xFFU, 0xFFU, 0xFFU};
    uint8_t id_rx[4] = {0};
    if (ExtFlash_Exchange(id_tx, id_rx, 4U) != HAL_OK)
    {
        return 0U;
    }
    return (id_rx[1] == 0xEFU && id_rx[2] == 0x40U && id_rx[3] == 0x15U) ? 1U : 0U;
}

uint8_t BootFlash_ExtRead(uint32_t addr, uint8_t *buf, uint32_t len)
{
    if (buf == NULL || len == 0U || addr >= OTA_EXT_LOG_GUARD_ADDR ||
        len > (OTA_EXT_LOG_GUARD_ADDR - addr))
    {
        return 0U;
    }
    uint32_t offset = 0U;
    while (offset < len)
    {
        uint16_t chunk = (uint16_t)((len - offset) > EXT_PAGE_SIZE ? EXT_PAGE_SIZE : (len - offset));
        uint32_t cur = addr + offset;
        spi_tx_buf[0] = 0x03U;
        spi_tx_buf[1] = (uint8_t)(cur >> 16);
        spi_tx_buf[2] = (uint8_t)(cur >> 8);
        spi_tx_buf[3] = (uint8_t)cur;
        memset(&spi_tx_buf[4], 0xFF, chunk);
        if (ExtFlash_Exchange(spi_tx_buf, spi_rx_buf, (uint16_t)(4U + chunk)) != HAL_OK)
        {
            return 0U;
        }
        memcpy(buf + offset, &spi_rx_buf[4], chunk);
        offset += chunk;
    }
    return 1U;
}

uint8_t BootFlash_ExtEraseSector4K(uint32_t addr)
{
    if ((addr & (EXT_SECTOR_SIZE - 1U)) != 0U ||
        addr >= OTA_EXT_LOG_GUARD_ADDR ||
        (addr + EXT_SECTOR_SIZE) > OTA_EXT_LOG_GUARD_ADDR)
    {
        return 0U;
    }
    if (!ExtFlash_WaitReady(500U) || !ExtFlash_WriteEnable())
    {
        return 0U;
    }
    uint8_t cmd[4] = {
        0x20U,
        (uint8_t)(addr >> 16),
        (uint8_t)(addr >> 8),
        (uint8_t)addr
    };
    uint8_t rx[4] = {0};
    if (ExtFlash_Exchange(cmd, rx, 4U) != HAL_OK)
    {
        return 0U;
    }
    if (!ExtFlash_WaitReady(1000U))
    {
        return 0U;
    }

    for (uint32_t p = 0U; p < EXT_SECTOR_SIZE; p += EXT_PAGE_SIZE)
    {
        if (!BootFlash_ExtRead(addr + p, verify_page_buf, EXT_PAGE_SIZE))
        {
            return 0U;
        }
        for (uint16_t i = 0U; i < EXT_PAGE_SIZE; ++i)
        {
            if (verify_page_buf[i] != 0xFFU)
            {
                return 0U;
            }
        }
    }
    return 1U;
}

uint8_t BootFlash_ExtWritePage(uint32_t addr, const uint8_t *data, uint16_t len)
{
    if (data == NULL || len == 0U || len > EXT_PAGE_SIZE ||
        ((addr & (EXT_PAGE_SIZE - 1U)) + len) > EXT_PAGE_SIZE ||
        addr >= OTA_EXT_LOG_GUARD_ADDR ||
        len > (OTA_EXT_LOG_GUARD_ADDR - addr))
    {
        return 0U;
    }
    if (!ExtFlash_WaitReady(200U) || !ExtFlash_WriteEnable())
    {
        return 0U;
    }
    spi_tx_buf[0] = 0x02U;
    spi_tx_buf[1] = (uint8_t)(addr >> 16);
    spi_tx_buf[2] = (uint8_t)(addr >> 8);
    spi_tx_buf[3] = (uint8_t)addr;
    memcpy(&spi_tx_buf[4], data, len);
    if (ExtFlash_Exchange(spi_tx_buf, spi_rx_buf, (uint16_t)(4U + len)) != HAL_OK)
    {
        return 0U;
    }
    if (!ExtFlash_WaitReady(200U))
    {
        return 0U;
    }
    if (!BootFlash_ExtRead(addr, verify_page_buf, len))
    {
        return 0U;
    }
    return memcmp(data, verify_page_buf, len) == 0 ? 1U : 0U;
}

uint8_t BootFlash_ExtCalcCrc32(uint32_t addr, uint32_t len, uint32_t *out_crc32)
{
    if (out_crc32 == NULL || len == 0U || addr >= OTA_EXT_LOG_GUARD_ADDR ||
        len > (OTA_EXT_LOG_GUARD_ADDR - addr))
    {
        return 0U;
    }
    uint32_t crc = Ota_Crc32Begin();
    uint32_t offset = 0U;
    while (offset < len)
    {
        BootFlash_FeedWatchdog();
        uint16_t chunk = (uint16_t)((len - offset) > EXT_PAGE_SIZE ? EXT_PAGE_SIZE : (len - offset));
        if (!BootFlash_ExtRead(addr + offset, io_page_buf, chunk))
        {
            return 0U;
        }
        crc = Ota_Crc32Update(crc, io_page_buf, chunk);
        offset += chunk;
    }
    *out_crc32 = Ota_Crc32End(crc);
    return 1U;
}

uint32_t BootFlash_InternalCalcCrc32(uint32_t addr, uint32_t len)
{
    uint32_t crc = Ota_Crc32Begin();
    uint32_t offset = 0U;
    while (offset < len)
    {
        BootFlash_FeedWatchdog();
        uint32_t chunk = (len - offset) > EXT_SECTOR_SIZE ? EXT_SECTOR_SIZE : (len - offset);
        crc = Ota_Crc32Update(crc, (const void *)(addr + offset), chunk);
        offset += chunk;
    }
    return Ota_Crc32End(crc);
}

uint8_t BootFlash_BackupAppToSlotB(uint32_t size)
{
    if (size < OTA_MIN_IMAGE_SIZE || size > OTA_APP_MAX_SIZE)
    {
        return 0U;
    }
    uint32_t offset = 0U;
    while (offset < size)
    {
        BootFlash_FeedWatchdog();
        if ((offset & (EXT_SECTOR_SIZE - 1U)) == 0U)
        {
            if (!BootFlash_ExtEraseSector4K(OTA_EXT_SLOT_B_ADDR + offset))
            {
                return 0U;
            }
        }
        uint16_t chunk = (uint16_t)((size - offset) > EXT_PAGE_SIZE ? EXT_PAGE_SIZE : (size - offset));
        memcpy(io_page_buf, (const void *)(OTA_APP_ADDR + offset), chunk);
        if (!BootFlash_ExtWritePage(OTA_EXT_SLOT_B_ADDR + offset, io_page_buf, chunk))
        {
            return 0U;
        }
        offset += chunk;
    }
    uint32_t slot_b_crc = 0U;
    if (!BootFlash_ExtCalcCrc32(OTA_EXT_SLOT_B_ADDR, size, &slot_b_crc))
    {
        return 0U;
    }
    return slot_b_crc == BootFlash_InternalCalcCrc32(OTA_APP_ADDR, size) ? 1U : 0U;
}

typedef struct
{
    uint32_t sector_id;
    uint32_t start;
    uint32_t size;
} AppSectorDesc;

static const AppSectorDesc app_sectors[] = {
    {FLASH_SECTOR_4, 0x08010000UL,  64UL * 1024UL},
    {FLASH_SECTOR_5, 0x08020000UL, 128UL * 1024UL},
    {FLASH_SECTOR_6, 0x08040000UL, 128UL * 1024UL},
    {FLASH_SECTOR_7, 0x08060000UL, 128UL * 1024UL},
    {FLASH_SECTOR_8, 0x08080000UL, 128UL * 1024UL}
};

uint8_t BootFlash_EraseAppSectors(uint32_t size)
{
    if (size < OTA_MIN_IMAGE_SIZE || size > OTA_APP_MAX_SIZE)
    {
        return 0U;
    }
    const uint32_t app_end = OTA_APP_ADDR + size;

    if (HAL_FLASH_Unlock() != HAL_OK)
    {
        return 0U;
    }
    __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_EOP | FLASH_FLAG_OPERR | FLASH_FLAG_WRPERR |
                           FLASH_FLAG_PGAERR | FLASH_FLAG_PGPERR | FLASH_FLAG_PGSERR);

    uint8_t ok = 1U;
    for (size_t i = 0U; i < sizeof(app_sectors) / sizeof(app_sectors[0]); ++i)
    {
        uint32_t sec_start = app_sectors[i].start;
        uint32_t sec_end = sec_start + app_sectors[i].size;
        if (sec_start >= app_end || sec_end <= OTA_APP_ADDR)
        {
            continue;
        }
        BootFlash_FeedWatchdog();
        FLASH_EraseInitTypeDef erase = {0};
        erase.TypeErase = FLASH_TYPEERASE_SECTORS;
        erase.Banks = FLASH_BANK_1;
        erase.Sector = app_sectors[i].sector_id;
        erase.NbSectors = 1U;
        erase.VoltageRange = FLASH_VOLTAGE_RANGE_3;
        uint32_t sector_error = 0U;
        if (HAL_FLASHEx_Erase(&erase, &sector_error) != HAL_OK || sector_error != 0xFFFFFFFFUL)
        {
            ok = 0U;
            break;
        }
        BootFlash_FeedWatchdog();
    }
    HAL_FLASH_Lock();
    return ok;
}

uint8_t BootFlash_ProgramAppFromExtSlot(uint32_t ext_addr, uint32_t size)
{
    if (size < OTA_MIN_IMAGE_SIZE || size > OTA_APP_MAX_SIZE ||
        (ext_addr != OTA_EXT_SLOT_A_ADDR && ext_addr != OTA_EXT_SLOT_B_ADDR))
    {
        return 0U;
    }
    if (HAL_FLASH_Unlock() != HAL_OK)
    {
        return 0U;
    }
    __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_EOP | FLASH_FLAG_OPERR | FLASH_FLAG_WRPERR |
                           FLASH_FLAG_PGAERR | FLASH_FLAG_PGPERR | FLASH_FLAG_PGSERR);

    uint8_t ok = 1U;
    uint32_t offset = 0U;
    while (offset < size)
    {
        BootFlash_FeedWatchdog();
        uint16_t chunk = (uint16_t)((size - offset) > EXT_PAGE_SIZE ? EXT_PAGE_SIZE : (size - offset));
        memset(io_page_buf, 0xFF, EXT_PAGE_SIZE);
        if (!BootFlash_ExtRead(ext_addr + offset, io_page_buf, chunk))
        {
            ok = 0U;
            break;
        }
        for (uint16_t i = 0U; i < chunk; i += 4U)
        {
            uint32_t word = 0U;
            memcpy(&word, &io_page_buf[i], 4U);
            uint32_t dst = OTA_APP_ADDR + offset + i;
            if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, dst, word) != HAL_OK ||
                *(__IO uint32_t *)dst != word)
            {
                ok = 0U;
                break;
            }
        }
        if (!ok)
        {
            break;
        }
        offset += chunk;
    }
    HAL_FLASH_Lock();
    return ok;
}
