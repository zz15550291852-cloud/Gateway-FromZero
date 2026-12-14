# Gateway_FromZero V2.0 模块 A（CR1220 硬件 RTC + 校时 + BKP 黑匣子）真机验收报告

> **验收日期**：2026-11-30  
> **目标版本**：`v2.0.2`（`Gateway_FromZero.bin`，`73,884 bytes`，`SP=0x20020000`，`Reset=0x080185D1`，`CRC32=0x52D9CE0B`）  
> **验收日志**：`真机OTA与RTC验收日志.txt`

---

## 一、实现特性总览

严格遵循 `Gateway_FromZero_V2最终整合落地方案.md` 落地，未改动 `Gateway_FromZero.ioc` 与 `SystemClock_Config()`（保持 `HSI 16MHz + LSI 32kHz` 原样）：

1. **硬件 RTC 与独立 LSE 启动**：
   - 新增 `Core/Inc/gateway_rtc.h` / `Core/Src/gateway_rtc.c`；
   - 独立使能 `LSE 32.768kHz`（`5000ms` 超时且过程持续喂 `IWDG`；超时仅置 `time_valid = 0`，**绝不回退到 `LSI`**）；
   - 若检测到 `RCC->BDCR` 已选定 `LSE` 且 `RTCEN=1`，**零触碰 `RTCSEL` 与日历初始化**，并在 `RTC_BKP0R == 0x32F2A501UL` 且日历合法时直接置 `restored_from_vbat = 1` 接管运行（彻底规避 CubeMX 重置备份域问题）；
   - 遵循 ST 勘误 `ES0182 §2.9.2` 与 `RM0090 §26.3.7`：读取 `SSR -> TR -> DR -> SSR` 一致性复核后，尾部紧跟 `(void)RTC->DR` 解除影子寄存器锁定。
2. **BKP 故障黑匣子**：
   - 在 `GatewayDiagnostics_LogReset()` 清除 `RCC->CSR` 前写入带魔法数（`0xB4C7`）与 XOR 校验和的 `RTC->BKP1R`（高 16 位累计重启次数 `boots`、低 16 位累计 `iwdg` 复位次数）与 `RTC->BKP2R`（最近复位原因码）；预留 `RTC->BKP3R` 供后续 V2 模块 B 记录 `last_sd_seq`。
3. **结构化 `NetworkRecord` 与 `"LOG2"` 升级**：
   - `Core/Inc/stm32f4xx_hal_conf.h`：修正 `HSE_VALUE = 8000000U`；
   - `Core/Inc/gateway_record.h`：`NetworkRecord` 扩至 `152 B`（含 `_Static_assert`），追加 `unix_time`、`temp_x10`、`hum_x10`、`relay`、`time_valid`、`quality`、`reserved=0`；
   - `Core/Src/flash_log.c`：`FLASH_LOG_MAGIC` 升至 `0x32474F4C ("LOG2")`；
   - `Core/Src/sample_task.c`：每次采样瞬间冻结 `unix_time` 与 `time_valid`。
4. **命令、遥测、OLED 与上位机协同**：
   - `Core/Src/gateway_command.c`：新增 `TIME` 查询（含 `utc / valid / lse / vbat / boots / iwdg / bdcr`）与 `TIME <unix>` 校时（校验 `2025~2099` 窗口）；`STATUS` 追加 `rtc / utc / boots / iwdg`；
   - `Core/Src/gateway_mqtt.c`：遥测上报增加 `utc=%lu tv=%u`；
   - `Core/Src/gateway_display.c`：OLED 实时显示东八区日期时间（`YYYY-MM-DD HH:MM:SS`）与 `RST / B / W` 复位计数，`displayTask` 栈扩至 `2048 B`（`.su` 测算 `Display_Run=208B` + `FormatRows=176B` + `UtcToDateTime=152B` 充裕安全）；
   - `gateway_mqtt.py`：顶部新增「立即校时」按钮与「连接后自动校时」复选框，收到 `tv=1` 遥测自动在行尾附带 `[YYYY-MM-DD HH:MM:SS]`（UTC+8）。

---

## 二、真机调试发现与根因修复（高价值排障案例）

1. **`v2.0.0` 首测 `lse=0`**：未在 `SET_BIT(PWR->CR, PWR_CR_DBP)` 后循环等待 `PWR->CR & PWR_CR_DBP` 真正置 1 且 LSE 等待窗口偏短（3s < HAL 5s），导致 `RCC->BDCR |= RCC_BDCR_LSEON` 可能被备份域写保护丢弃。加入 `Rtc_EnableBackupAccess()` 循环等待与 `5000ms` 超时后，真机立即稳定读出 `lse=1 bdcr=0x00008103`。
2. **`v2.0.1` 复测秒针每 ~31 秒跳变一次**：定位为 `Rtc_ReadRawUtc()` 读取 `ssr2 = RTC->SSR` 校验跨秒后，**根据 RM0090 §26.3.7 规则，读 `RTC_SSR` 会再次锁住 `RTC_TR` 和 `RTC_DR` 影子寄存器**；未在其后补读 `(void)RTC->DR;` 解锁，造成硬件更新被锁定直至中断恰好打入双指令缝隙才释放。补上尾部 `(void)RTC->DR;` 后，`v2.0.2` 遥测每 2 秒精确递增 `+2s`。

---

## 三、实机 OTA 与全项验收结果（`v2.0.2`）

- **OTA 推送**：`73,884 B`，`retries=[0,0,0,0]`（0 重传），耗时 `49.43s`，收到 `DONE` 并重启；
- **试跑转正**：`VERSION fw=2.0.2 ota=CONFIRMED attempts=0 err=0`；
- **VBAT 与 LSE**：上电无需再初始化即自动恢复计时：`TIME utc=1796021377 valid=1 lse=1 vbat=1 boots=3 iwdg=0 bdcr=0x00008103`；
- **校时与走时**：`TIME 1796021378` 返回 `TIME result=OK utc=1796021378 valid=1`，静置 3.5 秒复查升至 `1796021381`（`delta=3s`）；
- **STATUS 与遥测**：`STATUS ... rtc=OK utc=1796021381 boots=3 iwdg=0`；遥测 `seq=188..199` 连续按采集周期精确递增 `+2s`（`tv=1`）。

---

## 四、给用户的 CR1220 彻底断电保持实测指引（手动 1 分钟验收）

1. 打开桌面的 `网关MQTT上位机.lnk`，先**取消勾选**顶部右侧的「**连接后自动校时**」（这一步很关键，避免板子重连时上位机自动重写时间）；
2. **拔掉开发板的所有外部供电**（拔掉 USB 供电线和外部 12V 电源，仅靠刚才装好的 CR1220 纽扣电池维持 VBAT），静置 **5~10 分钟**；
3. 重新接上主电启动：
   - 观察板子 OLED 第 2 行是否**直接显示正确的当前北京时间**（而不是 `TIME: UNSYNC`）；
   - 上位机收到的遥测数据应直接带有 `[2026-11-30 ...]` 准确时间戳；
   - 点击「**查询板子状态**」，确认 `rtc=OK`，且 `boots` 计数比之前增加 1（本轮测试结束时已记录到 `boots=3`）。
4. 验证完毕后，重新勾选上位机的「**连接后自动校时**」即可日常使用。
