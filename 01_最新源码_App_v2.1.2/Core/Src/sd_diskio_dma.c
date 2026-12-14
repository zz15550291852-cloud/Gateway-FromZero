/* SDIO 4-bit DMA 磁盘驱动与 FatFs diskio 桥接（修复 CTRL_SYNC 与对齐中转语义）。 */
#include "sd_diskio_dma.h"
#include "gateway_clock.h"
#include "gateway_rtc.h"
#include "diskio.h"
#include "cmsis_os.h"
#include <string.h>

#define SD_SECTOR_BYTES     512U
#define SD_IO_TIMEOUT_MS    5000U
#define SD_SYNC_TIMEOUT_MS  2000U
#define SD_OPER_CLOCK_DIV   10U /* 48 MHz / (10 + 2) = 4.0 MHz，满足 ES0182 §2.4.6 */

SD_HandleTypeDef hsd;
DMA_HandleTypeDef hdma_sdio_rx;
DMA_HandleTypeDef hdma_sdio_tx;

static __ALIGNED(4) uint8_t sd_scratch[SD_SECTOR_BYTES];
static osSemaphoreId_t sd_dma_sem;
static volatile uint8_t sd_dma_err;
static uint8_t sd_hw_ready;

static uint8_t Sd_IsDmaSafeBuffer(const void *ptr)
{
    uint32_t addr = (uint32_t)ptr;
    return ((addr & 0x3UL) == 0UL && addr >= 0x20000000UL && addr < 0x20020000UL) ? 1U : 0U;
}

static uint8_t Sd_WaitCardTransfer(uint32_t timeout_ms)
{
    uint32_t start = osKernelGetTickCount();
    while ((uint32_t)(osKernelGetTickCount() - start) < timeout_ms)
    {
        if (HAL_SD_GetCardState(&hsd) == HAL_SD_CARD_TRANSFER)
        {
            return 1U;
        }
        osDelay(1U);
    }
    return 0U;
}

static void Sd_DrainSemaphore(void)
{
    if (sd_dma_sem != NULL)
    {
        while (osSemaphoreAcquire(sd_dma_sem, 0U) == osOK) {}
    }
}

void HAL_SD_MspInit(SD_HandleTypeDef *sd_handle)
{
    if (sd_handle->Instance != SDIO)
    {
        return;
    }

    __HAL_RCC_SDIO_CLK_ENABLE();
    __HAL_RCC_DMA2_CLK_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();
    __HAL_RCC_GPIOD_CLK_ENABLE();

    GPIO_InitTypeDef gpio = {0};
    gpio.Mode = GPIO_MODE_AF_PP;
    gpio.Pull = GPIO_NOPULL; /* 板载 10K 外部上拉已焊 */
    gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    gpio.Alternate = GPIO_AF12_SDIO;

    gpio.Pin = GPIO_PIN_8 | GPIO_PIN_9 | GPIO_PIN_10 | GPIO_PIN_11 | GPIO_PIN_12;
    HAL_GPIO_Init(GPIOC, &gpio);

    gpio.Pin = GPIO_PIN_2;
    HAL_GPIO_Init(GPIOD, &gpio);

    hdma_sdio_rx.Instance = DMA2_Stream3;
    hdma_sdio_rx.Init.Channel = DMA_CHANNEL_4;
    hdma_sdio_rx.Init.Direction = DMA_PERIPH_TO_MEMORY;
    hdma_sdio_rx.Init.PeriphInc = DMA_PINC_DISABLE;
    hdma_sdio_rx.Init.MemInc = DMA_MINC_ENABLE;
    hdma_sdio_rx.Init.PeriphDataAlignment = DMA_PDATAALIGN_WORD;
    hdma_sdio_rx.Init.MemDataAlignment = DMA_MDATAALIGN_WORD;
    hdma_sdio_rx.Init.Mode = DMA_PFCTRL;
    hdma_sdio_rx.Init.Priority = DMA_PRIORITY_VERY_HIGH;
    hdma_sdio_rx.Init.FIFOMode = DMA_FIFOMODE_ENABLE;
    hdma_sdio_rx.Init.FIFOThreshold = DMA_FIFO_THRESHOLD_FULL;
    hdma_sdio_rx.Init.MemBurst = DMA_MBURST_INC4;
    hdma_sdio_rx.Init.PeriphBurst = DMA_PBURST_INC4;
    (void)HAL_DMA_Init(&hdma_sdio_rx);
    __HAL_LINKDMA(sd_handle, hdmarx, hdma_sdio_rx);

    hdma_sdio_tx.Instance = DMA2_Stream6;
    hdma_sdio_tx.Init.Channel = DMA_CHANNEL_4;
    hdma_sdio_tx.Init.Direction = DMA_MEMORY_TO_PERIPH;
    hdma_sdio_tx.Init.PeriphInc = DMA_PINC_DISABLE;
    hdma_sdio_tx.Init.MemInc = DMA_MINC_ENABLE;
    hdma_sdio_tx.Init.PeriphDataAlignment = DMA_PDATAALIGN_WORD;
    hdma_sdio_tx.Init.MemDataAlignment = DMA_MDATAALIGN_WORD;
    hdma_sdio_tx.Init.Mode = DMA_PFCTRL;
    hdma_sdio_tx.Init.Priority = DMA_PRIORITY_VERY_HIGH;
    hdma_sdio_tx.Init.FIFOMode = DMA_FIFOMODE_ENABLE;
    hdma_sdio_tx.Init.FIFOThreshold = DMA_FIFO_THRESHOLD_FULL;
    hdma_sdio_tx.Init.MemBurst = DMA_MBURST_INC4;
    hdma_sdio_tx.Init.PeriphBurst = DMA_PBURST_INC4;
    (void)HAL_DMA_Init(&hdma_sdio_tx);
    __HAL_LINKDMA(sd_handle, hdmatx, hdma_sdio_tx);

    /* 严格遵循 V2 规范：DMA 抢占优先级 5 高于 SDIO 的 6，且 >= MaxSyscall(5)。 */
    HAL_NVIC_SetPriority(DMA2_Stream3_IRQn, 5U, 0U);
    HAL_NVIC_EnableIRQ(DMA2_Stream3_IRQn);
    HAL_NVIC_SetPriority(DMA2_Stream6_IRQn, 5U, 0U);
    HAL_NVIC_EnableIRQ(DMA2_Stream6_IRQn);
    HAL_NVIC_SetPriority(SDIO_IRQn, 6U, 0U);
    HAL_NVIC_EnableIRQ(SDIO_IRQn);
}

void HAL_SD_MspDeInit(SD_HandleTypeDef *sd_handle)
{
    if (sd_handle->Instance != SDIO)
    {
        return;
    }

    HAL_NVIC_DisableIRQ(SDIO_IRQn);
    HAL_NVIC_DisableIRQ(DMA2_Stream3_IRQn);
    HAL_NVIC_DisableIRQ(DMA2_Stream6_IRQn);

    (void)HAL_DMA_DeInit(&hdma_sdio_rx);
    (void)HAL_DMA_DeInit(&hdma_sdio_tx);
    HAL_GPIO_DeInit(GPIOC, GPIO_PIN_8 | GPIO_PIN_9 | GPIO_PIN_10 | GPIO_PIN_11 | GPIO_PIN_12);
    HAL_GPIO_DeInit(GPIOD, GPIO_PIN_2);
    __HAL_RCC_SDIO_CLK_DISABLE();
}

void HAL_SD_TxCpltCallback(SD_HandleTypeDef *sd_handle)
{
    (void)sd_handle;
    if (sd_dma_sem != NULL)
    {
        (void)osSemaphoreRelease(sd_dma_sem);
    }
}

void HAL_SD_RxCpltCallback(SD_HandleTypeDef *sd_handle)
{
    (void)sd_handle;
    if (sd_dma_sem != NULL)
    {
        (void)osSemaphoreRelease(sd_dma_sem);
    }
}

void HAL_SD_ErrorCallback(SD_HandleTypeDef *sd_handle)
{
    (void)sd_handle;
    sd_dma_err = 1U;
    if (sd_dma_sem != NULL)
    {
        (void)osSemaphoreRelease(sd_dma_sem);
    }
}

void HAL_SD_AbortCallback(SD_HandleTypeDef *sd_handle)
{
    (void)sd_handle;
    sd_dma_err = 1U;
    if (sd_dma_sem != NULL)
    {
        (void)osSemaphoreRelease(sd_dma_sem);
    }
}

uint8_t SdDisk_HardwareInit(void)
{
    if (sd_hw_ready)
    {
        return 1U;
    }
    if (!GatewayClock_IsSdio48MHzReady())
    {
        return 0U;
    }
    if (sd_dma_sem == NULL)
    {
        static const osSemaphoreAttr_t sem_attr = {.name = "sdDmaSem"};
        sd_dma_sem = osSemaphoreNew(1U, 0U, &sem_attr);
        if (sd_dma_sem == NULL)
        {
            return 0U;
        }
    }

    SdDisk_HardwareDeInit();

    hsd.Instance = SDIO;
    hsd.Init.ClockEdge = SDIO_CLOCK_EDGE_RISING;
    hsd.Init.ClockBypass = SDIO_CLOCK_BYPASS_DISABLE;
    hsd.Init.ClockPowerSave = SDIO_CLOCK_POWER_SAVE_DISABLE;
    hsd.Init.BusWide = SDIO_BUS_WIDE_1B;
    hsd.Init.HardwareFlowControl = SDIO_HARDWARE_FLOW_CONTROL_DISABLE;
    hsd.Init.ClockDiv = SD_OPER_CLOCK_DIV;

    if (HAL_SD_Init(&hsd) != HAL_OK)
    {
        SdDisk_HardwareDeInit();
        return 0U;
    }
    if (HAL_SD_ConfigWideBusOperation(&hsd, SDIO_BUS_WIDE_4B) != HAL_OK)
    {
        SdDisk_HardwareDeInit();
        return 0U;
    }
    if (!Sd_WaitCardTransfer(SD_SYNC_TIMEOUT_MS))
    {
        SdDisk_HardwareDeInit();
        return 0U;
    }

    sd_hw_ready = 1U;
    return 1U;
}

void SdDisk_HardwareDeInit(void)
{
    sd_hw_ready = 0U;
    if (hsd.Instance == SDIO && hsd.State != HAL_SD_STATE_RESET)
    {
        (void)HAL_SD_DeInit(&hsd);
    }
    memset(&hsd, 0, sizeof(hsd));
    hsd.Instance = SDIO;
    hsd.State = HAL_SD_STATE_RESET;
}

uint8_t SdDisk_IsCardReady(void)
{
    return (sd_hw_ready && GatewayClock_IsSdio48MHzReady()) ? 1U : 0U;
}

uint32_t SdDisk_GetTotalMB(void)
{
    if (!sd_hw_ready || hsd.SdCard.LogBlockSize == 0U)
    {
        return 0U;
    }
    uint64_t bytes = (uint64_t)hsd.SdCard.LogBlockNbr * (uint64_t)hsd.SdCard.LogBlockSize;
    return (uint32_t)(bytes / (1024ULL * 1024ULL));
}

DSTATUS disk_initialize(BYTE pdrv)
{
    if (pdrv != 0U)
    {
        return STA_NOINIT;
    }
    return SdDisk_HardwareInit() ? 0U : STA_NOINIT;
}

DSTATUS disk_status(BYTE pdrv)
{
    if (pdrv != 0U || !sd_hw_ready)
    {
        return STA_NOINIT;
    }
    return 0U;
}

static DRESULT Sd_TransferBlocks(uint8_t is_write, void *buf, uint32_t sector, uint32_t count)
{
    if (!sd_hw_ready || !Sd_WaitCardTransfer(SD_IO_TIMEOUT_MS))
    {
        return RES_NOTRDY;
    }

    sd_dma_err = 0U;
    Sd_DrainSemaphore();

    HAL_StatusTypeDef st = is_write
        ? HAL_SD_WriteBlocks_DMA(&hsd, (uint8_t *)buf, sector, count)
        : HAL_SD_ReadBlocks_DMA(&hsd, (uint8_t *)buf, sector, count);
    if (st != HAL_OK)
    {
        (void)HAL_SD_Abort(&hsd);
        return RES_ERROR;
    }

    if (osSemaphoreAcquire(sd_dma_sem, SD_IO_TIMEOUT_MS) != osOK || sd_dma_err != 0U)
    {
        (void)HAL_SD_Abort(&hsd);
        return RES_ERROR;
    }

    if (!Sd_WaitCardTransfer(SD_IO_TIMEOUT_MS))
    {
        return RES_ERROR;
    }
    return RES_OK;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, DWORD sector, UINT count)
{
    if (pdrv != 0U || buff == NULL || count == 0U)
    {
        return RES_PARERR;
    }
    if (!sd_hw_ready)
    {
        return RES_NOTRDY;
    }

    if (Sd_IsDmaSafeBuffer(buff))
    {
        return Sd_TransferBlocks(0U, buff, (uint32_t)sector, (uint32_t)count);
    }

    for (UINT i = 0U; i < count; ++i)
    {
        DRESULT res = Sd_TransferBlocks(0U, sd_scratch, (uint32_t)(sector + i), 1U);
        if (res != RES_OK)
        {
            return res;
        }
        memcpy(buff + (i * SD_SECTOR_BYTES), sd_scratch, SD_SECTOR_BYTES);
    }
    return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, DWORD sector, UINT count)
{
    if (pdrv != 0U || buff == NULL || count == 0U)
    {
        return RES_PARERR;
    }
    if (!sd_hw_ready)
    {
        return RES_NOTRDY;
    }

    if (Sd_IsDmaSafeBuffer(buff))
    {
        return Sd_TransferBlocks(1U, (void *)buff, (uint32_t)sector, (uint32_t)count);
    }

    for (UINT i = 0U; i < count; ++i)
    {
        memcpy(sd_scratch, buff + (i * SD_SECTOR_BYTES), SD_SECTOR_BYTES);
        DRESULT res = Sd_TransferBlocks(1U, sd_scratch, (uint32_t)(sector + i), 1U);
        if (res != RES_OK)
        {
            return res;
        }
    }
    return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    if (pdrv != 0U)
    {
        return RES_PARERR;
    }
    if (!sd_hw_ready)
    {
        return RES_NOTRDY;
    }

    switch (cmd)
    {
        case CTRL_SYNC:
            return Sd_WaitCardTransfer(SD_SYNC_TIMEOUT_MS) ? RES_OK : RES_ERROR;

        case GET_SECTOR_COUNT:
            if (buff == NULL) return RES_PARERR;
            *(DWORD *)buff = (DWORD)hsd.SdCard.LogBlockNbr;
            return RES_OK;

        case GET_SECTOR_SIZE:
            if (buff == NULL) return RES_PARERR;
            *(WORD *)buff = (WORD)hsd.SdCard.LogBlockSize;
            return RES_OK;

        case GET_BLOCK_SIZE:
            if (buff == NULL) return RES_PARERR;
            *(DWORD *)buff = (DWORD)(hsd.SdCard.LogBlockSize / SD_SECTOR_BYTES);
            return RES_OK;

        default:
            return RES_PARERR;
    }
}

DWORD get_fattime(void)
{
    uint32_t utc = 0U;
    if (!GatewayRtc_GetUtc(&utc))
    {
        return ((DWORD)(2025U - 1980U) << 25) | ((DWORD)1U << 21) | ((DWORD)1U << 16);
    }
    GatewayDateTime dt;
    GatewayRtc_UtcToDateTime(utc + 8UL * 3600UL, &dt);
    uint32_t yr = dt.year >= 1980U ? (uint32_t)(dt.year - 1980U) : 0UL;
    return ((DWORD)yr << 25) |
           ((DWORD)dt.month << 21) |
           ((DWORD)dt.day << 16) |
           ((DWORD)dt.hour << 11) |
           ((DWORD)dt.minute << 5) |
           ((DWORD)(dt.second / 2U));
}
