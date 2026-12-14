# Gateway_FromZero 远程 OTA Bootloader 架构设计与实机验收手册

> **编制日期**：2026-11-30  
> **涵盖工程**：`02_最新源码_Bootloader_v1.0`（`0x08000000`） + `Gateway_FromZero`（`0x08010000`）  
> **同步成果**：已完成 V1 源码全部 3 个实锤缺陷清零（`SoftTimer` 24.86 天停写修复、`sample_task.c` `req_id` 命令队列防误关继电器、`network_task.c` 空队列 `osErrorResource` 修复）。

---

## 一、存储分区规划（绝不干扰现有日志与未来 V2.0）

### 1.1 片内 Flash 分区（STM32F407VGT6 1024 KiB）

| 分区 | 扇区 | 起始地址 | 大小 | 用途说明 |
| :--- | :--- | :--- | :--- | :--- |
| **Bootloader** | Sector 0 ~ 2 | `0x0800 0000` | `48 KiB` | 极简裸机引导程序（HSI 16MHz、USART1、SPI1 250kbps、IWDG），当前实编仅 ~14 KiB |
| **OTA Meta** | Sector 3 | `0x0800 C000` | `16 KiB` | 64B 追加写入槽（共 256 槽），满扇区才擦除，防掉电撕裂 |
| **App 主区** | Sector 4 ~ 8（含 9~11 预留） | `0x0801 0000` | `960 KiB`（镜像上限 `512 KiB`） | `Gateway_FromZero` FreeRTOS 应用固件，启动后重定向 `SCB->VTOR = 0x08010000` |

### 1.2 W25Q16JV 外部 Flash 分区（2048 KiB）

| 分区 | 地址范围 | 大小 | 用途说明 |
| :--- | :--- | :--- | :--- |
| **Slot A（新包暂存）** | `0x000000 ~ 0x07FFFF` | `512 KiB` | App 后台从 W5500 Socket0 下载新固件的写入槽，写每页读回比对 + 整包重读 CRC32 |
| **Slot B（回滚备份）** | `0x080000 ~ 0x0FFFFF` | `512 KiB` | Bootloader 在覆写片内 App 前，先把旧版健康 App 完整备份至此 |
| **保留空白区** | `0x100000 ~ 0x1F7FFF` | `992 KiB` | 未使用（严禁 OTA 模块访问 `>= 0x100000` 地址） |
| **循环日志区** | `0x1F8000 ~ 0x1FFFFF` | `32 KiB` | 原 V1/V2 温湿度掉电补传日志区，完全隔离零冲突 |

---

## 二、防变砖与自动回滚状态机（`OtaMeta` 64 字节追加记录）

1. **首次出厂启动**：Sector 3 为全 `0xFF`，Bootloader 校验 `0x08010000` 向量表合法后直接跳转 App；App 的 `GatewayOta_Init()` 自动计算片内出厂固件精确长度与 CRC32，写入一条 `OTA_STATE_CONFIRMED` 基线记录。
2. **远程下载（零影响业务）**：收到 MQTT `OTA [port]` 后，`netTask` 在 `!FlashLog_IsBusy()` 时切 Socket 0 连接 `192.168.10.100:6000` 拉取 `1024 B` 分块（每块带 `chunk_crc32`，停等重传），逐页写入 Slot A；全程 `logTask` 照常每 2s 采集、控继电器并将样本缓存在 RAM 128 槽队列中。
3. **防覆盖坏备份**：Bootloader 见到 `OTA_STATE_PENDING_COPY` 后，先验 Slot A 整包 CRC32 和向量表；在备份旧 App 到 Slot B 之前，**先校验当前片内 App CRC32 是否仍等于 `active_crc32`**——若搬运中途掉电二次进 Bootloader，绝不用残缺片内固件覆盖 Slot B 的好备份！
4. **3 次试跑自动回滚**：擦写片内 App 并全量比对 CRC32 通过后，置 `OTA_STATE_TRIAL_BOOT (boot_attempts = 1)` 跳转新 App。
   - **正常固件**：运行满 `15 秒` 且传感器成功采样一次 + W5500 就绪后，App 将状态追加写为 `OTA_STATE_CONFIRMED`。
   - **坏固件（崩溃 / 死循环 / 无法联网）**：每次重启 `boot_attempts++`，累计 **3 次** 未转正时，Bootloader 自动校验并从 **Slot B** 恢复上一版健康固件，置 `last_error = OTA_ERR_TRIAL_ROLLBACK` 后正常开机！

---

## 三、上板操作与分步验收指南

### 第 1 步：首次合并烧录（ST-LINK 仅需这一次）
在 `01_最新源码_App_v2.1.2` 目录打开终端执行（需确保 ST-LINK 已连接开发板且供电正常）：
```powershell
.venv-mqtt\Scripts\python.exe tools\merge_and_flash.py --build --flash
```
- 烧录后打开串口助手（`USART1 115200`），应立即看到：
  1. `[BOOT] STM32F407 OTA Bootloader v1.0 (0x08000000)`
  2. `[BOOT] W25Q16JV probe=1` -> `[BOOT] Jumping to App @ 0x08010000...`
  3. `APP fw=1.1.0 ota=CONFIRMED attempts=0 err=0`

### 第 2 步：正常远程 OTA 升级演练（`v1.1.0 -> v1.1.1`）
1. 先打开常用 MQTT 接收窗口（监听 `192.168.10.100:1883` 的 Broker）：
   ```powershell
   .venv-mqtt\Scripts\python.exe gateway_mqtt.py
   ```
2. 生成 `v1.1.1` 升级包（同时自动还原工作区干净源码）：
   ```powershell
   .venv-mqtt\Scripts\python.exe tools\merge_and_flash.py --build --patch 1 --out-bin Debug\ota_v1_1_1.bin --restore-clean-build
   ```
3. 启动 OTA 推送服务端并自动通过 MQTT 触发板子下载：
   ```powershell
   .venv-mqtt\Scripts\python.exe tools\ota_server.py --bin Debug\ota_v1_1_1.bin --version 1.1.1 --trigger-mqtt
   ```
4. **验收现象**：
   - 终端看到推送进度 `0% -> 100%` 与 `收到 DONE`；
   - 串口打印 `[BOOT] Backing up active app ... to Slot B` -> `[BOOT] OTA copy OK! Starting trial #1 of v1.1.1`；
   - 新固件开机正常运行 15 秒后串口打印 `[OTA] Trial confirmed! fw=1.1.1 is now permanent`；
   - MQTT 窗口发送 `VERSION`（或用直连）返回 `VERSION fw=1.1.1 ota=CONFIRMED attempts=0 err=0`。

### 第 3 步：真机“坏固件 3 次崩溃自动回滚”极限验收
1. 编译一个开机 3.5 秒故意崩溃重启的测试包 `v1.1.9`：
   ```powershell
   .venv-mqtt\Scripts\python.exe tools\merge_and_flash.py --build --patch 9 --simulate-crash --out-bin Debug\ota_v1_1_9_crash.bin --restore-clean-build
   ```
2. 推送测试包：
   ```powershell
   .venv-mqtt\Scripts\python.exe tools\ota_server.py --bin Debug\ota_v1_1_9_crash.bin --version 1.1.9 --trigger-mqtt
   ```
3. **验收现象**：
   - 串口依次出现 `Trial #1` -> `Simulating crash` -> `Trial #2` -> `Simulating crash` -> `Trial #3` -> `Simulating crash`；
   - 第 4 次进 Bootloader 打印：`[BOOT] Trial boot exhausted (3 failures)!` -> `[BOOT] Attempting rollback from Slot B...` -> `[BOOT] Rollback OK! Restored v1.1.1`；
   - 板子自动恢复至 `v1.1.1` 并正常联网上报，MQTT 发送 `VERSION` 确认版本回到 `1.1.1` 且 `err=6`（`OTA_ERR_TRIAL_ROLLBACK`）！

---

## 四、2026-11-30 真机全流程验收实测记录与排障亮点

### 4.1 实机端到端验收通过清单
- **出厂镜像烧录与冷启动**：`Gateway_Bootloader.bin`（`14,308 B`，`CRC32=0x6F51EEDF`）+ `Gateway_FromZero.bin`（`v1.1.0`，`68,108 B`，`CRC32=0x7F9ACC28`）合并为 `factory_merged.bin`（`133,644 B`），ST-LINK 烧录至 `0x08000000` 并成功跳转 App；`VERSION` 返回 `VERSION fw=1.1.0 ota=CONFIRMED attempts=0 err=0`。
- **远程 OTA 升级 `v1.1.0 -> v1.1.1`**：256 B 分块拉取 `68,108 B` 全程 **`retries=[0,0,0,0]`（0 重传、耗时 46.82s）**，收到 `OTA result=REBOOT version=1.1.1 size=68108 retries=[0,0,0,0]`；Bootloader 备份 `v1.1.0` 至外部 Flash `Slot B` 并刷入 `v1.1.1`，开机 15s 自动转正后 `VERSION` 返回 `VERSION fw=1.1.1 ota=CONFIRMED attempts=0 err=0`。
- **3 次崩溃自动回滚（`v1.1.1 -> v1.1.9 -> v1.1.1`）**：远程推送 `ota_v1_1_9_crash.bin`（`67,956 B`，`CRC32=0xD4F2BD9D`），期间在 `84.8%` 与 `95.7%` 触发两次发送侧毛刺后由断点重连机制无缝续传至 `100.0%`；板子经历 3 次 3.5s 崩溃重启后自动从 `Slot B` 恢复 `v1.1.1`，重新连网后返回 `VERSION fw=1.1.1 ota=IDLE attempts=0 err=6` 与 `STATUS sensor=OK hum_x10=211 temp_x10=276 relay=0 mode=AUTO period_ms=2000 on_x10=310 off_x10=305`。
- **Sector 3 (`0x0800C000`) 实读轨迹**：通过 ST-LINK 热连读出 `seq=1..11` 共 11 个连续 64B 追加槽（`seq=1` 基线 `v1.1.0` → `seq=2..5` 升级 `v1.1.1` 并转正 → `seq=6..10` 推送 `v1.1.9` 并记录 `attempts=1,2,3` → `seq=11` 自动回滚至 `v1.1.1` 且 `last_error=6`），`0x0800C2C0` 之后保持全 `0xFF` 未擦除。
- 详细日志见：`真机OTA与回滚验收日志.txt` 与 `真机崩溃回滚验收日志.txt`。

### 4.2 实机排障案例（秋招面试硬核素材）
1. **高密读取触发 W5500 `Sn_RX_RD` 错位与 MISO 1-bit 毛刺**：初版 `1024 B @ 250 kbps` 拉包时出现较高块校验失败且偶发字节流偏移（通过对比错位魔数 `0x71BB4613` 与固件机器码锁定偏移）。根治措施：① `OTA_NET_CHUNK_SIZE` 降为 `256 B` 与外部 Flash 页对齐，SPI1 降为 `125 kbps`（`PRESCALER_128`）；② 在 `Core/Src/w5500.c` 为 `Sn_RX_RD/Sn_TX_WR/Sn_TX_RD` 加连续双读一致保护，并对 32B RX 数据在提交 `RECV` 前加本地双读 `memcmp` 校验（注意不可在 `RECV (0x40)` 命令前读回核对新 `Sn_RX_RD`，W5500 硬件需执行 `RECV` 后才锁存新读指针）；③ 在 `Core/Src/gateway_ota.c` 与 `tools/ota_server.py` 增加断开断点续传。

