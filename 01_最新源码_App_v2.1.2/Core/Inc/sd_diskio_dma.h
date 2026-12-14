#ifndef SD_DISKIO_DMA_H
#define SD_DISKIO_DMA_H

#include "stm32f4xx_hal.h"
#include <stdint.h>

extern SD_HandleTypeDef hsd;
extern DMA_HandleTypeDef hdma_sdio_rx;
extern DMA_HandleTypeDef hdma_sdio_tx;

uint8_t SdDisk_HardwareInit(void);
void SdDisk_HardwareDeInit(void);
uint8_t SdDisk_IsCardReady(void);
uint32_t SdDisk_GetTotalMB(void);

#endif /* SD_DISKIO_DMA_H */
