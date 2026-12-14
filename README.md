# Gateway-FromZero v2.1.2 工业物联网边缘网关

基于 **STM32F407VGT6** 与 **FreeRTOS** 的工业边缘数据采集与远程运维网关（`Gateway_FromZero v2.1.2` App + `Gateway_Bootloader v1.0`），集成以太网通信、Modbus RS485 采集、本地 Flash/TF 卡双级存储、OLED 状态显示、硬件 RTC 校时以及支持崩溃回滚的远程 OTA 升级。

- **硬件平台**：`STM32F407VGT6` + `W5500` + `W25Q16JV` + `SP3485` + `OLED SSD1306 (I2C1)` + `CR1220 LSE RTC` + `SDIO 4-bit DMA TF 卡`
- **固件基线**：`Gateway_FromZero v2.1.2`（App） + `Gateway_Bootloader v1.0`

---

## 实验台架实拍

![硬件实验台架实拍](./03_硬件参考原理图与台架实拍/hardware_testbench_photo.jpg)

---

## 核心真机验收实测指标

| 验收项目 | 实测结果 |
| :--- | :--- |
| 编译器构建状态 | `0 Error / 0 Warning` |
| `v2.1.2` 自动验收（`verify_v2_1_2_ota_batch.py`） | **`10 / 10 PASS`** |
| 远程 TCP:6000 OTA 升级 | `73.91 s` · 0 重试推送转正 `fw=2.1.2 ota=CONFIRMED` |
| 75 秒稳态采集与批写 | 37 条采样平均周期 **`2.00 s`**，TF 卡归档精确呈 `+16` 锯齿波（`4635 -> 4651 -> 4667 -> 4683`） |
| TF 卡 CSV 文件级逐行验真 | `554 / 554` 行 CRC32 校验 **100% 通过**，零跳号、零重复，热拔卡隔离后插回无缝续写 |
| 热插卡 I2C1 OLED 自愈（`v2.1.1`） | 9-SCL 脉冲 + STOP + 外设硬复位，免断电自动恢复刷新 |

---

## 仓库目录结构

```text
Gateway-FromZero/
├── 00_资料包目录与版本说明.md          # 资料包总览与版本说明
├── 01_最新源码_App_v2.1.2/             # 网关主程序源码、上位机/OTA 工具与固件产物
├── 02_最新源码_Bootloader_v1.0/        # Bootloader 源码、链接脚本与固件产物
├── 03_硬件参考原理图与台架实拍/        # 开发板与 W5500 原理图及台架实拍图
├── 04_最新真机调试与验收结果/          # OTA 回滚、RTC、TF 卡归档、长稳测试报告与脚本
└── 05_项目说明文档/                    # 项目完整说明文档 (.docx)
```

---

## 核心文档与模块导航

- **App 源码与工具（v2.1.2）**：[01_最新源码_App_v2.1.2/](./01_最新源码_App_v2.1.2/)
  - 核心业务与驱动：`Core/Src/`（含 `flash_log.c`、`gateway_sd.c`、`sd_diskio_dma.c`、`gateway_rtc.c`、`gateway_ota.c`、`gateway_display.c`、`sample_task.c`、`network_task.c`、`rs485_modbus.c` 等）
  - 上位机与烧录工具：`gateway_mqtt.py`、`gateway_host.py`、`tools/merge_and_flash.py`、`tools/ota_server.py`
  - 已构建固件产物：`固件产物_bin/`（`Gateway_FromZero.bin`、`factory_merged.bin`）
- **Bootloader 源码（v1.0）**：[02_最新源码_Bootloader_v1.0/](./02_最新源码_Bootloader_v1.0/)（含 `Core/`、`Makefile`、`STM32F407VGTX_BOOT.ld` 与 `固件产物_bin/Gateway_Bootloader.bin`）
- **硬件原理图与实拍**：[03_硬件参考原理图与台架实拍/](./03_硬件参考原理图与台架实拍/)（含 `开发板原理图.pdf`、`w5500_module_schematic.pdf/.png`、`board_schematic_0.png`、`board_schematic_1.png`）
- **真机验收报告与自动化脚本**：[04_最新真机调试与验收结果/](./04_最新真机调试与验收结果/)
  - [远程 OTA 与 Bootloader 设计与操作手册](./04_最新真机调试与验收结果/OTA与崩溃回滚验收/Gateway_FromZero_远程OTA_Bootloader设计与操作手册.md)
  - [V2_RTC 模块真机验收报告](./04_最新真机调试与验收结果/RTC与校时验收/V2_RTC模块真机验收报告.md)
  - [V2_模块B_TF卡归档真机验收报告](./04_最新真机调试与验收结果/TF卡与v2.1.2验收/V2_模块B_TF卡归档真机验收报告.md)
  - [自动化验收脚本目录](./04_最新真机调试与验收结果/自动化验收脚本/)（`verify_v2_1_0_sd_ota.py` ~ `verify_v2_1_2_ota_batch.py`）
  - [长稳测试报告目录](./04_最新真机调试与验收结果/长稳测试报告/)（`soak_report_v2.txt`、`soak_summary_v2.json`）
- **项目完整说明文档**：[Gateway_FromZero_项目说明文档_v2.1.2.docx](./05_项目说明文档/Gateway_FromZero_项目说明文档_v2.1.2.docx)
