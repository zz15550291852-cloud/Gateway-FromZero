# Gateway_FromZero 工业设备联网网关

这是独立工程，基于已经验证的本地采集与温控功能整理。原联网工程保留在 Gateway_Learning。

## 当前功能

- STM32F407VGT6，HSI 16MHz。
- FreeRTOS CMSIS-RTOS2，HAL时基TIM6，系统tick 1ms。
- ledTask：PE5指示灯每500ms翻转。
- logTask 负责 RS485 采集、回差温控和串口日志，并把记录交给 `sampleQueue`。
- USART1 PA9/PA10，115200 8N1，USB转TTL日志。
- USART2 PA2/PA3，9600 8N1，IRQ优先级5，PC0控制RS485方向。
- 温湿度传感器地址1，继电器地址2、通道1；温度达到31.0℃吸合，降至30.5℃断开。
- Modbus CRC、响应检查、300ms接收等待、事务后50ms间隔。

- netTask 独占 SPI1 和 W5500，通过 MQTT 上报数据。直连 TCP 可按需开启，用于联调。
- `sampleQueue` 可存放 4 条 `NetworkRecord`。`uartMutex` 保护两个任务共用的 USART1 日志输出。

## 使用

1. 在 STM32CubeIDE 导入本工程，打开 `Gateway_FromZero.ioc`。在这里配置时钟、GPIO、USART、SPI、NVIC 和 FreeRTOS 对象，然后生成代码。FreeRTOS 的 `Tasks and Queues` 页面可查看任务和队列，`Mutexes` 页面可查看串口互斥量。
2. 在 VS Code 打开同一个工程目录，把业务代码放在 `USER CODE` 区域。队列的 `NetworkRecord` 类型在 `main.c` 的 `PTD` 区域定义。若 CubeIDE 配置变更增减了源文件，先在 CubeIDE 对 `Debug` 配置构建一次，让它刷新 `Debug` 下的 Makefile 和对象列表。
3. 在 VS Code 按 `Ctrl+Shift+B` 编译，按 `Ctrl+Alt+F8` 编译并烧录，按 `F5` 调试。

## TCP 联调

需要直连 TCP 联调时，将 `Core/Inc/gateway_config.h` 中的 `GATEWAY_TCP_DEBUG_ENABLED` 从 0 改为 1，重新编译并烧录。在网络助手监听 `192.168.10.100:5000`。收到网关上传的数据后，使用十六进制发送 `50 49 4E 47 0D 0A`，接收区切到文本模式查看 `PONG`。命令以换行结尾，支持 LF 和 CRLF。

串口日志中的 `relay=-1` 表示继电器状态尚未确认。传感器读取失败时会打印串口状态，并保留继电器原有状态。

## MQTT 上报

默认通过 W5500 Socket1 向电脑的 MQTT Broker 发布温湿度。开启直连 TCP 后，Socket0 用于 5000 端口的调试连接。两路共用网络任务，采集任务独立运行。

运行 VS Code 任务“网关：打开MQTT接收窗口”即可启动本地 Broker 和订阅窗口。依赖已安装在 `.venv-mqtt` 中。窗口可接收温湿度，也可点击“查询板子状态”发送 MQTT 请求并查看板子回复。详细操作见 [MQTT使用说明.md](MQTT使用说明.md)。
