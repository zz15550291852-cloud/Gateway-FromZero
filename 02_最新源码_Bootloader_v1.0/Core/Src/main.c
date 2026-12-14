#include "main.h"
#include "ota_shared.h"
#include "boot_flash.h"
#include "boot_meta.h"
#include <stdio.h>
#include <string.h>

IWDG_HandleTypeDef hiwdg;
SPI_HandleTypeDef hspi1;
UART_HandleTypeDef huart1;

static void SystemClock_Config(void);
static void MX_GPIO_Init(void);
static void MX_USART1_UART_Init(void);
static void MX_SPI1_Init(void);
static void MX_IWDG_Init(void);

static void Boot_Print(const char *msg)
{
    if (msg != NULL)
    {
        HAL_UART_Transmit(&huart1, (const uint8_t *)msg, (uint16_t)strlen(msg), 200U);
    }
}

static void Boot_Printf(const char *fmt, uint32_t a, uint32_t b, uint32_t c)
{
    char buf[128];
    int len = snprintf(buf, sizeof(buf), fmt, (unsigned long)a, (unsigned long)b, (unsigned long)c);
    if (len > 0 && len < (int)sizeof(buf))
    {
        HAL_UART_Transmit(&huart1, (const uint8_t *)buf, (uint16_t)len, 200U);
    }
}

static uint8_t Boot_IsAppVectorValid(void)
{
    uint32_t sp = *(__IO uint32_t *)OTA_APP_ADDR;
    uint32_t reset = *(__IO uint32_t *)(OTA_APP_ADDR + 4UL);
    return Ota_IsVectorTableValid(sp, reset);
}

static void Boot_JumpToApp(uint32_t app_addr)
{
    uint32_t app_sp = *(__IO uint32_t *)app_addr;
    uint32_t app_reset = *(__IO uint32_t *)(app_addr + 4UL);

    BootFlash_FeedWatchdog();
    HAL_Delay(5U);

    HAL_SPI_DeInit(&hspi1);
    HAL_UART_DeInit(&huart1);

    __disable_irq();
    SysTick->CTRL = 0U;
    SysTick->LOAD = 0U;
    SysTick->VAL = 0U;
    for (uint32_t i = 0U; i < 8U; ++i)
    {
        NVIC->ICER[i] = 0xFFFFFFFFUL;
        NVIC->ICPR[i] = 0xFFFFFFFFUL;
    }

    SCB->VTOR = app_addr;
    __DSB();
    __ISB();

    __set_CONTROL(0U);
    __set_MSP(app_sp);
    __enable_irq();

    ((void (*)(void))app_reset)();
}

static uint8_t Boot_TryRollbackFromSlotB(OtaMeta *meta, uint32_t err_reason)
{
    Boot_Print("[BOOT] Attempting rollback from Slot B...\r\n");
    if (meta->backup_size < OTA_MIN_IMAGE_SIZE || meta->backup_size > OTA_APP_MAX_SIZE)
    {
        meta->last_error = OTA_ERR_ROLLBACK_FAIL;
        BootMeta_Save(meta);
        return 0U;
    }

    uint32_t vec[2] = {0};
    if (!BootFlash_ExtRead(OTA_EXT_SLOT_B_ADDR, (uint8_t *)vec, sizeof(vec)) ||
        !Ota_IsVectorTableValid(vec[0], vec[1]))
    {
        meta->last_error = OTA_ERR_ROLLBACK_FAIL;
        BootMeta_Save(meta);
        return 0U;
    }

    uint32_t slot_b_crc = 0U;
    if (!BootFlash_ExtCalcCrc32(OTA_EXT_SLOT_B_ADDR, meta->backup_size, &slot_b_crc) ||
        slot_b_crc != meta->backup_crc32)
    {
        meta->last_error = OTA_ERR_ROLLBACK_FAIL;
        BootMeta_Save(meta);
        return 0U;
    }

    if (!BootFlash_EraseAppSectors(meta->backup_size) ||
        !BootFlash_ProgramAppFromExtSlot(OTA_EXT_SLOT_B_ADDR, meta->backup_size))
    {
        meta->last_error = OTA_ERR_ROLLBACK_FAIL;
        BootMeta_Save(meta);
        return 0U;
    }

    uint32_t app_crc = BootFlash_InternalCalcCrc32(OTA_APP_ADDR, meta->backup_size);
    if (app_crc != meta->backup_crc32 || !Boot_IsAppVectorValid())
    {
        meta->last_error = OTA_ERR_ROLLBACK_FAIL;
        BootMeta_Save(meta);
        return 0U;
    }

    meta->state = OTA_STATE_IDLE;
    meta->boot_attempts = 0U;
    meta->active_size = meta->backup_size;
    meta->active_crc32 = meta->backup_crc32;
    meta->active_version = meta->backup_version;
    meta->last_error = err_reason;
    BootMeta_Save(meta);
    Boot_Printf("[BOOT] Rollback OK! Restored v%lu.%lu.%lu\r\n",
                OTA_VER_MAJOR(meta->active_version),
                OTA_VER_MINOR(meta->active_version),
                OTA_VER_PATCH(meta->active_version));
    return 1U;
}

static void Boot_HandlePendingCopy(OtaMeta *meta, uint8_t flash_ok)
{
    if (!flash_ok)
    {
        Boot_Print("[BOOT] W25Q16JV init failed; aborting OTA copy\r\n");
        meta->state = OTA_STATE_IDLE;
        meta->last_error = OTA_ERR_SLOT_A_CRC;
        BootMeta_Save(meta);
        return;
    }

    if (meta->pending_size < OTA_MIN_IMAGE_SIZE || meta->pending_size > OTA_APP_MAX_SIZE)
    {
        meta->state = OTA_STATE_IDLE;
        meta->last_error = OTA_ERR_SLOT_A_CRC;
        BootMeta_Save(meta);
        return;
    }

    uint32_t vec[2] = {0};
    if (!BootFlash_ExtRead(OTA_EXT_SLOT_A_ADDR, (uint8_t *)vec, sizeof(vec)) ||
        !Ota_IsVectorTableValid(vec[0], vec[1]))
    {
        Boot_Print("[BOOT] Slot A vector table invalid\r\n");
        meta->state = OTA_STATE_IDLE;
        meta->last_error = OTA_ERR_SLOT_A_VECTOR;
        BootMeta_Save(meta);
        return;
    }

    uint32_t slot_a_crc = 0U;
    if (!BootFlash_ExtCalcCrc32(OTA_EXT_SLOT_A_ADDR, meta->pending_size, &slot_a_crc) ||
        slot_a_crc != meta->pending_crc32)
    {
        Boot_Printf("[BOOT] Slot A CRC mismatch: got=0x%08lX exp=0x%08lX\r\n",
                    slot_a_crc, meta->pending_crc32, 0U);
        meta->state = OTA_STATE_IDLE;
        meta->last_error = OTA_ERR_SLOT_A_CRC;
        BootMeta_Save(meta);
        return;
    }

    /* 仅当片内当前 App 仍与 active_crc32 一致且 Slot B 尚未备份该版本时，才备份旧固件 */
    if (meta->active_size >= OTA_MIN_IMAGE_SIZE && meta->active_size <= OTA_APP_MAX_SIZE)
    {
        uint8_t need_backup = 0U;
        if (meta->backup_size != meta->active_size || meta->backup_crc32 != meta->active_crc32)
        {
            need_backup = 1U;
        }
        else
        {
            uint32_t existing_b_crc = 0U;
            if (!BootFlash_ExtCalcCrc32(OTA_EXT_SLOT_B_ADDR, meta->backup_size, &existing_b_crc) ||
                existing_b_crc != meta->backup_crc32)
            {
                need_backup = 1U;
            }
        }

        if (need_backup)
        {
            uint32_t cur_app_crc = BootFlash_InternalCalcCrc32(OTA_APP_ADDR, meta->active_size);
            if (cur_app_crc == meta->active_crc32)
            {
                Boot_Printf("[BOOT] Backing up active app (%lu bytes) to Slot B...\r\n",
                            meta->active_size, 0U, 0U);
                if (!BootFlash_BackupAppToSlotB(meta->active_size))
                {
                    Boot_Print("[BOOT] Backup to Slot B failed; aborting OTA\r\n");
                    meta->state = OTA_STATE_IDLE;
                    meta->last_error = OTA_ERR_BACKUP_FAIL;
                    BootMeta_Save(meta);
                    return;
                }
                meta->backup_size = meta->active_size;
                meta->backup_crc32 = meta->active_crc32;
                meta->backup_version = meta->active_version;
                BootMeta_Save(meta);
            }
            else
            {
                Boot_Print("[BOOT] Internal app incomplete; keeping existing Slot B backup\r\n");
            }
        }
    }

    Boot_Printf("[BOOT] Erasing & programming App (%lu bytes) from Slot A...\r\n",
                meta->pending_size, 0U, 0U);
    if (!BootFlash_EraseAppSectors(meta->pending_size) ||
        !BootFlash_ProgramAppFromExtSlot(OTA_EXT_SLOT_A_ADDR, meta->pending_size))
    {
        Boot_Print("[BOOT] Internal flash program failed\r\n");
        Boot_TryRollbackFromSlotB(meta, OTA_ERR_PROGRAM_FAIL);
        return;
    }

    uint32_t new_crc = BootFlash_InternalCalcCrc32(OTA_APP_ADDR, meta->pending_size);
    if (new_crc != meta->pending_crc32 || !Boot_IsAppVectorValid())
    {
        Boot_Printf("[BOOT] App verify failed: got=0x%08lX exp=0x%08lX\r\n",
                    new_crc, meta->pending_crc32, 0U);
        Boot_TryRollbackFromSlotB(meta, OTA_ERR_APP_VERIFY);
        return;
    }

    meta->state = OTA_STATE_TRIAL_BOOT;
    meta->boot_attempts = 1U;
    meta->active_size = meta->pending_size;
    meta->active_crc32 = meta->pending_crc32;
    meta->active_version = meta->pending_version;
    meta->last_error = OTA_ERR_NONE;
    BootMeta_Save(meta);
    Boot_Printf("[BOOT] OTA copy OK! Starting trial #1 of v%lu.%lu.%lu\r\n",
                OTA_VER_MAJOR(meta->active_version),
                OTA_VER_MINOR(meta->active_version),
                OTA_VER_PATCH(meta->active_version));
}

int main(void)
{
    HAL_Init();
    SystemClock_Config();
    MX_GPIO_Init();
    MX_USART1_UART_Init();
    MX_SPI1_Init();
    MX_IWDG_Init();

    Boot_Print("\r\n[BOOT] STM32F407 OTA Bootloader v1.0 (0x08000000)\r\n");

    uint8_t flash_ok = BootFlash_Init();
    Boot_Printf("[BOOT] W25Q16JV probe=%lu\r\n", flash_ok, 0U, 0U);

    OtaMeta meta;
    if (BootMeta_Load(&meta))
    {
        Boot_Printf("[BOOT] Meta seq=%lu state=%lu attempts=%lu\r\n",
                    meta.seq, meta.state, meta.boot_attempts);
        if (meta.state == OTA_STATE_PENDING_COPY)
        {
            Boot_HandlePendingCopy(&meta, flash_ok);
        }
        else if (meta.state == OTA_STATE_TRIAL_BOOT)
        {
            if (meta.boot_attempts < OTA_MAX_BOOT_TRIALS)
            {
                meta.boot_attempts += 1U;
                BootMeta_Save(&meta);
                Boot_Printf("[BOOT] Trial boot #%lu / %lu\r\n",
                            meta.boot_attempts, OTA_MAX_BOOT_TRIALS, 0U);
            }
            else
            {
                Boot_Print("[BOOT] Trial boot exhausted (3 failures)!\r\n");
                if (flash_ok)
                {
                    Boot_TryRollbackFromSlotB(&meta, OTA_ERR_TRIAL_ROLLBACK);
                }
            }
        }
    }
    else
    {
        Boot_Print("[BOOT] No OtaMeta found; booting factory App\r\n");
    }

    if (Boot_IsAppVectorValid())
    {
        Boot_Print("[BOOT] Jumping to App @ 0x08010000...\r\n");
        Boot_JumpToApp(OTA_APP_ADDR);
    }

    Boot_Print("[BOOT] FATAL: No valid App at 0x08010000!\r\n");
    for (;;)
    {
        BootFlash_FeedWatchdog();
        HAL_GPIO_TogglePin(LED0_GPIO_Port, LED0_Pin);
        HAL_Delay(150U);
    }
}

static void SystemClock_Config(void)
{
    RCC_OscInitTypeDef RCC_OscInitStruct = {0};
    RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

    __HAL_RCC_PWR_CLK_ENABLE();
    __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);

    RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSI | RCC_OSCILLATORTYPE_LSI;
    RCC_OscInitStruct.HSIState = RCC_HSI_ON;
    RCC_OscInitStruct.HSICalibrationValue = RCC_HSICALIBRATION_DEFAULT;
    RCC_OscInitStruct.LSIState = RCC_LSI_ON;
    RCC_OscInitStruct.PLL.PLLState = RCC_PLL_NONE;
    if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
    {
        Error_Handler();
    }

    RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_SYSCLK |
                                  RCC_CLOCKTYPE_PCLK1 | RCC_CLOCKTYPE_PCLK2;
    RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_HSI;
    RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
    RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV1;
    RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV1;
    if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_0) != HAL_OK)
    {
        Error_Handler();
    }
}

static void MX_IWDG_Init(void)
{
    hiwdg.Instance = IWDG;
    hiwdg.Init.Prescaler = IWDG_PRESCALER_256;
    hiwdg.Init.Reload = 2499U;
    if (HAL_IWDG_Init(&hiwdg) != HAL_OK)
    {
        Error_Handler();
    }
}

static void MX_SPI1_Init(void)
{
    hspi1.Instance = SPI1;
    hspi1.Init.Mode = SPI_MODE_MASTER;
    hspi1.Init.Direction = SPI_DIRECTION_2LINES;
    hspi1.Init.DataSize = SPI_DATASIZE_8BIT;
    hspi1.Init.CLKPolarity = SPI_POLARITY_LOW;
    hspi1.Init.CLKPhase = SPI_PHASE_1EDGE;
    hspi1.Init.NSS = SPI_NSS_SOFT;
    hspi1.Init.BaudRatePrescaler = SPI_BAUDRATEPRESCALER_128;
    hspi1.Init.FirstBit = SPI_FIRSTBIT_MSB;
    hspi1.Init.TIMode = SPI_TIMODE_DISABLE;
    hspi1.Init.CRCCalculation = SPI_CRCCALCULATION_DISABLE;
    hspi1.Init.CRCPolynomial = 10U;
    if (HAL_SPI_Init(&hspi1) != HAL_OK)
    {
        Error_Handler();
    }
}

static void MX_USART1_UART_Init(void)
{
    huart1.Instance = USART1;
    huart1.Init.BaudRate = 115200U;
    huart1.Init.WordLength = UART_WORDLENGTH_8B;
    huart1.Init.StopBits = UART_STOPBITS_1;
    huart1.Init.Parity = UART_PARITY_NONE;
    huart1.Init.Mode = UART_MODE_TX_RX;
    huart1.Init.HwFlowCtl = UART_HWCONTROL_NONE;
    huart1.Init.OverSampling = UART_OVERSAMPLING_16;
    if (HAL_UART_Init(&huart1) != HAL_OK)
    {
        Error_Handler();
    }
}

static void MX_GPIO_Init(void)
{
    GPIO_InitTypeDef GPIO_InitStruct = {0};

    __HAL_RCC_GPIOE_CLK_ENABLE();
    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();

    HAL_GPIO_WritePin(LED0_GPIO_Port, LED0_Pin, GPIO_PIN_SET);
    HAL_GPIO_WritePin(GPIOB, FLASH_CS_Pin | W5500_CS_Pin | W5500_RST_Pin, GPIO_PIN_SET);

    GPIO_InitStruct.Pin = LED0_Pin;
    GPIO_InitStruct.Mode = GPIO_MODE_OUTPUT_PP;
    GPIO_InitStruct.Pull = GPIO_NOPULL;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(LED0_GPIO_Port, &GPIO_InitStruct);

    GPIO_InitStruct.Pin = FLASH_CS_Pin | W5500_CS_Pin | W5500_RST_Pin;
    GPIO_InitStruct.Mode = GPIO_MODE_OUTPUT_PP;
    GPIO_InitStruct.Pull = GPIO_NOPULL;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(GPIOB, &GPIO_InitStruct);
}

void Error_Handler(void)
{
    __disable_irq();
    while (1) {}
}
