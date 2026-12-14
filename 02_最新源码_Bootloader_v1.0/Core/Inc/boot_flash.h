#ifndef BOOT_FLASH_H
#define BOOT_FLASH_H

#include <stdint.h>

/* 外部 W25Q16JV 与片内 Flash 搬运、擦除、校验接口 */
uint8_t BootFlash_Init(void);
uint8_t BootFlash_ExtRead(uint32_t addr, uint8_t *buf, uint32_t len);
uint8_t BootFlash_ExtEraseSector4K(uint32_t addr);
uint8_t BootFlash_ExtWritePage(uint32_t addr, const uint8_t *data, uint16_t len);
uint8_t BootFlash_ExtCalcCrc32(uint32_t addr, uint32_t len, uint32_t *out_crc32);

uint32_t BootFlash_InternalCalcCrc32(uint32_t addr, uint32_t len);
uint8_t BootFlash_BackupAppToSlotB(uint32_t size);
uint8_t BootFlash_EraseAppSectors(uint32_t size);
uint8_t BootFlash_ProgramAppFromExtSlot(uint32_t ext_addr, uint32_t size);

/* 在长耗时擦写阶段手动喂狗（若 IWDG 未启用则写入 KR 无副作用） */
void BootFlash_FeedWatchdog(void);

#endif /* BOOT_FLASH_H */
