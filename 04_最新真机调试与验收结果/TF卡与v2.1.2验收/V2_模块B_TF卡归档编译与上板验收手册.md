# Gateway_FromZero V2.0 模块 B（TF 卡 SDIO 4-bit DMA + FatFs 冷热分层归档）编译与上板验收手册

> **编译日期**：2026-11-30  
> **目标版本**：`v2.1.0`（当前**仅编译与静态审计完毕，未烧录、未远程推送上板**，待 TF 卡完成 H2testw 校验并插入开发板后再上板验收）

---

## 一、编译产物与内存静态审计

| 项目 | 实测指标 | 说明 |
| :--- | :--- | :--- |
| **App 镜像** | `固件产物_bin/Gateway_FromZero.bin` | `107,944 bytes` (`< 512 KB`), `SP=0x20020000`, `Reset=0x0801AAD9`, `CRC32=0x9F9ADB6D` |
| **出厂合并包** | `固件产物_bin/factory_merged.bin` | `173,480 bytes`（`Bootloader + v2.1.0`） |
| **编译警告 / 错误** | **0 error / 0 warning** | `-Wall` 全量干净编译通过 |
| **Flash 段大小** | `text=107,732 B`, `data=204 B` | `~105.4 KiB` |
| **SRAM 静态占用** | `data + bss = 66,760 B` (`65.2 KiB / 128 KiB`) | 其中 `ucHeap = 28,672 B (0x7000)` 扩至 28 KiB |
| **CCMRAM 占用** | **0 B** (`.ccmram = 0x0`) | DMA 缓冲区绝不落入 CCMRAM |

### DMA / FatFs 关键变量主 SRAM 地址审计（摘自 `Debug/Gateway_FromZero.map`）
- `sd_fs`: `0x200059ac` (`0x230 B`, 4B 对齐)
- `sd_fil`: `0x20005bdc` (`0x228 B`, 4B 对齐)
- `sd_tail_buf`: `0x20005e48` (`0x800 B`, 4B 对齐)
- `sd_batch`: `0x20006648` (`0xa40 B`)
- `sd_write_buf`: `0x20007088` (`0xa00 B`, 4B 对齐)
- `sd_scratch`: `0x20007da0` (`0x200 B`, 4B 对齐)

---

## 二、核心架构与新增文件说明

严格按照 `Gateway_FromZero_V2最终整合落地方案.md` V2 系统架构设计规范实现：

1. **独立 HSE → PLL 48 MHz 时钟**：`Core/Inc/gateway_clock.h` / `Core/Src/gateway_clock.c`
   - 不改 `Gateway_FromZero.ioc` 与 `SystemClock_Config()`（保持 `SYSCLK = HSI 16 MHz`，SPI1 维持低干扰速度）；
   - 独立配置 `8 MHz HSE` → `M=4, N=96, P=4, Q=4` 输出 `PLLQ = 48 MHz` 专供 SDIO，超时仅置 `sd_clock_ok = 0` 隔离 SD，不影响主业务。
2. **SDIO 4-bit DMA 与模板缺陷修复**：`Core/Inc/sd_diskio_dma.h` / `Core/Src/sd_diskio_dma.c` / `Core/Src/stm32f4xx_it.c`
   - 1-bit `400 kHz` 枚举后切换 4-bit @ **`4.0 MHz` (`ClockDiv=10`)**，满足 `ES0182 §2.4.6`；
   - 严格设置中断优先级：`DMA2_Stream3_IRQn = 5`、`DMA2_Stream6_IRQn = 5`、`SDIO_IRQn = 6`；
   - `CTRL_SYNC` 真正轮询卡回到 `HAL_SD_CARD_TRANSFER`；非对齐或非主 SRAM 指针强制经由 `sd_scratch[512]` 中转，严格以当次 DMA 回调及卡就绪状态判定 `RES_OK`。
3. **SPI1 单任务独占双进度归档与 3s 保护窗**：`Core/Inc/flash_log.h` / `Core/Src/flash_log.c`
   - `sdTask` 绝不触碰 SPI1 与 `W25Q16JV`；`netTask` 在 `!FlashLog_IsBusy()` 时按递增 `id` 投喂值副本到 `sd_feed_queue`；
   - 开机 3s `FLASH_SD_PROBING` 窗口禁止擦除可能未归档扇区；SD 在线时必须同时满足「网络双 ACK + `id <= flash_sd_acked_id`」才回收扇区；无卡高水位时放行回收并累加 `gap` 缺口计数。
4. **`sdTask` 每日 CSV 归档与断电自愈**：`Core/Inc/gateway_sd.h` / `Core/Src/gateway_sd.c` / `Core/Inc/ffconf.h`
   - 按 `UTC+8` 写入 `0:/LOGS/YYYY/MM/DD.CSV`（未校时写入 `0:/LOGS/UNSYNC/BOOT.CSV`）；每行附带 `,CRC32`；
   - 满足 **16 条 OR 60 秒 OR 跨日/校时切文件 OR NOR 高水位** 即触发 `f_write` + `f_sync`；
   - 每次挂载自动扫描尾部至多 2KB 并校验行 CRC32，发现断电半截行自动 `f_lseek -> f_truncate -> f_sync` 截断修复并累加 `trunc`；
   - 剩余空间 `< 10%` 自动按最老日期清理 `/LOGS/` 白名单文件；热拔卡或 I/O 报错立即卸载隔离、5s 低频重连，不阻塞采集与 MQTT。
5. **交互扩展**：`Core/Src/gateway_command.c` 新增 `SD` 查询指令并在 `STATUS` 追加 `sd=...`；`Core/Src/gateway_display.c` 第 5 行显示 `FL:<pending> SD:<state>`；`Core/Src/gateway_diagnostics.c` 新增 `sdTask` 栈监控。

---

## 三、H2testw 验卡完成后的上板验收步骤

1. 等待电脑上 H2testw 对 `F:\` 跑完并确认 **「0 错误」** 后，删除 `1.h2w、2.h2w...` 测试文件（或右键快速格式化 `F:\` 为 `FAT32`）并安全弹出；
2. 把 TF 卡插进开发板卡槽（也可以先不插卡上电，测一轮无卡降级隔离再插卡）；
3. 用上位机脚本 `gateway_mqtt.py` 选 `固件产物_bin/Gateway_FromZero.bin`（版本号填 `2.1.0`）点 **「一键远程 OTA」** 推上板；
4. 上线转正后，点 **「查询板子状态」**（看 `sd=OK`），或在终端用命令/上位机验证 `SD` 状态（`arch_id`、`free_mb`、`trunc=0`、`ioerr=0`），运行几分钟后拔卡插电脑检查 `0:/LOGS/2026/11/30.CSV` 内容。
