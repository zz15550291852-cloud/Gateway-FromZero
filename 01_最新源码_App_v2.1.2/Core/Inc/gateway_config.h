#ifndef GATEWAY_CONFIG_H
#define GATEWAY_CONFIG_H

/* 默认只使用 MQTT。改为 1 可启用 Socket0 的 5000 端口直连联调。 */
#ifndef GATEWAY_TCP_DEBUG_ENABLED
#define GATEWAY_TCP_DEBUG_ENABLED 0
#endif

/* 断点调试时可设为 1，实测看门狗复位时保持 0。 */
#ifndef GATEWAY_IWDG_FREEZE_ON_DEBUG
#define GATEWAY_IWDG_FREEZE_ON_DEBUG 0
#endif

/* 固件语义版本号（供 OTA 校验与 VERSION 命令查询，可在编译参数 -D 中覆盖）。 */
#ifndef GATEWAY_APP_VERSION_MAJOR
#define GATEWAY_APP_VERSION_MAJOR 2U
#endif

#ifndef GATEWAY_APP_VERSION_MINOR
#define GATEWAY_APP_VERSION_MINOR 1U
#endif

#ifndef GATEWAY_APP_VERSION_PATCH
#define GATEWAY_APP_VERSION_PATCH 2U
#endif

/* 设为 1 可编译“试跑崩溃测试固件”，开机数秒后主动重启以验证 3 次失败自动回滚。 */
#ifndef GATEWAY_OTA_SIMULATE_CRASH
#define GATEWAY_OTA_SIMULATE_CRASH 0
#endif

#endif
