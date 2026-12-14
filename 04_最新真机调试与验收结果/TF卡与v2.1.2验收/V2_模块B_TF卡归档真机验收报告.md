# Gateway_FromZero V2.0 模块 B（TF 卡 SDIO 4-bit DMA + FatFs 归档）及 v2.1.2 最终真机验收报告

> **验收日期**：2026-11-30  
> **当前在板固件**：`v2.1.2`（`109,712 B`，`CRC32=0x2B831B09`，已转正 `CONFIRMED`）  
> **存储介质**：台电 32GB TF 卡（H2testw 前 2048 MB 写入/校验 0 错误，FAT32，`free_mb=29827`）  
> **整体验收结论**：**v2.1.2 全部 10 项严格自动验收 100% PASS（`exit_code=0`）**；已完成三方代码评审揪出的 5 项边界漏洞与性能缺陷整改并上板复验通过。

---

## 一、实测证据与脚本索引

1. **`v2.1.2` OTA + RTC 校验 + 16 条攒批 10 项严格验收日志（100% PASS）**：`v2_1_2_OTA与16条批写严格验收日志.txt`
2. **`v2.1.1`（OLED I2C1 9-SCL 总线自愈）OTA 与运行日志**：`v2_1_1_OTA与I2C自愈验收日志.txt`
3. **`v2.1.0` 首轮历史日志（归档留存，含首轮脚本未发 ACK 及追平期统计说明）**：`v2_1_0_OTA与SD首轮真机验收日志.txt`、`v2_1_0_SD持续归档续测日志.txt`
4. **验收脚本**：`verify_v2_1_2_ota_batch.py`

---

## 二、`v2.1.2` 针对三方代码评审落实的 5 项加固与整改

1. **P0-1 修复空 NOR 插旧卡 / 热换空卡的水位残留与挂载代次竞态**（`Core/Inc/flash_log.h`、`Core/Src/flash_log.c`、`Core/Src/gateway_sd.c`）
   - `SdSyncReport` 新增单调递增 `mount_gen`（挂载代次），`netTask` 丢弃旧代次的迟到 `SD_EVT_ARCHIVED` / `SD_EVT_OFFLINE` 回执；
   - `FlashLog_SetSdState()` 新增 `reset_watermark` 参数：每次重新挂盘或换卡时无条件重置 `flash_sd_acked_id`（含 `0U` 空卡场景）；当 `newest == 0U`（空 NOR）或 `rep.id > newest` 时强制从 `0` 同步，严禁新记录被旧卡高 ID 误判为已归档。
2. **P0-2 修复校时回拨后断电漏修当前 CSV 坏尾与 `max_id` 误读**（`Core/Src/gateway_sd.c`）
   - 开机 `Sd_ScanAndRepairStartup()` 除扫描 `BOOT.CSV` 和字典序最大日期外，在 RTC 有效时额外补扫东八区今日与昨日 CSV；
   - 新增 `sd_verified_path` 惰性校验机制：每次切换写入目标文件路径前，先对该目标文件执行 `Sd_RepairAndFindMaxId()`，确保任何时间回拨路径上的半截行都被先截断再追加。
3. **P0-3 修复 RTC 锁死整个调度器 400 ms 与校时失败残留有效标志**（`Core/Inc/gateway_rtc.h`、`Core/Src/gateway_rtc.c`、`Core/Src/main.c`）
   - 引入独立优先级继承互斥锁 `rtcMtx`（`GatewayRtc_InitSync()`）串行化 RTC 寄存器访问，将长时等待从 `osKernelLock()` 调度器锁中彻底移出，仅对内存快照 `rtc_state` 做微秒级临界保护；
   - `GatewayRtc_SetUtc()` 进入 `INIT` 修改日历前先撤销 `RTC->BKP0R = 0UL` 与 `rtc_state.time_valid = 0U`，同步并读回校验 `diff <= 2s` 后再提交有效标志。
4. **P1 修复高水位判据常驻为真导致 16 条批写失效**（`Core/Src/flash_log.c`）
   - 将 `FlashLog_IsHighWater()` 从“统计物理已用槽 `>= 96`”修正为：**未归档记录数 `>= 64`（半盘），或下一个即将被擦除回收的扇区中仍存在未归档有效记录**，从而在稳态下恢复真正的 16 条 / 60 秒批写。
5. **P2 采样时间戳前置到传感读取边界**（`Core/Src/sample_task.c`）
   - 在 `Sensor_Read()` 返回后立即捕获 `GatewayRtc_GetUtc()` 与 `HAL_GetTick()`，避免先调串口打印阻塞拉偏采样时间戳。

---

## 三、`v2.1.2` 真机实测验收结果（10 / 10 PASS）

| 检查项 | 实测结果 | 判定 |
| :--- | :--- | :---: |
| **远程 OTA 推送 & 转正** | `109,712 B`（0 重试），耗时 `73.91 s`；15s 后 `VERSION fw=2.1.2 ota=CONFIRMED attempts=0 err=0` | **PASS** |
| **TIME 范围拦截与合法校时** | `TIME 1000` → `INVALID range=2025-2099`；`TIME 1796037299` → `result=OK utc=1796037299 valid=1` | **PASS** |
| **硬件 RTC & 看门狗计数** | `TIME utc=1796037376 valid=1 lse=1 vbat=1 boots=26 iwdg=0 bdcr=0x00008103` | **PASS** |
| **稳态 2 秒实时采集上报** | 75s 观测期稳态 `37` 条，**平均间隔 `2.00 s`**（`min=1.68s, max=2.33s`） | **PASS** |
| **16 条攒批落盘机制实证** | `pend`: `11->13->0->2->5->7->10->12->15->1->4->6->9->11->14->0`；`arch_id`: `4635 -> 4651 (+16) -> 4667 (+16) -> 4683 (+16)`（`max_pend=15, max_arch_jump=16`） | **PASS** |
| **SDIO 与容错计数器** | 全程 `state=OK clk=1 free_mb=29827 trunc=0 ioerr=0 gap=0` | **PASS** |

### 历史版本已获实测项与待测边界说明
* **PC 端 TF 卡文件核验（`v2.1.0` 时实测 `F:\LOGS\2026\11\30.CSV`）**：`25,546 B`，**`554 / 554` 行逐行 CRC32 校验 100% 通过**，`id = 3169..3722` 0 重复 0 跳号，FAT32 时间戳 `2026/11/30 18:01:28` 与末条 UTC 一致。
* **热拔卡隔离与免断电 OLED I2C 自愈（`v2.1.0` / `v2.1.1` 实测）**：热拔卡写失败触发 `ioerr=1` 安全隔离并插回无缝续写；热插卡 3.3V 浪涌触发 BOR 复位导致 `I2C1` 锁死后，`v2.1.1` 上线即通过 `PB8/PB9` 9-SCL + STOP + 硬复位免断电救活 OLED。
* **诚实声明的尚未执行极端故障注入项**：
  1. 目前运行期间 `trunc=0` 仅验证正常路径未产生损坏行；尚未执行过人工写入半截坏行或写盘瞬间切断主电来实测 `trunc` 递增自愈路径（代码 `Sd_RepairAndFindMaxId` 已在位且经静态审查与 `v2.1.2` 回拨补扫加固）；
  2. “清空 NOR 后插回旧卡”与“校时回拨后断电”两项缺陷已于 `v2.1.2` 完成源码根治并重编上板运行正常，尚未单独构造清空 NOR 芯片 + 注入旧卡的台架破坏性实验。
