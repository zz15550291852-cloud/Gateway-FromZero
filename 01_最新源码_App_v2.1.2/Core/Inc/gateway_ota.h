#ifndef GATEWAY_OTA_H
#define GATEWAY_OTA_H

#include <stddef.h>
#include <stdint.h>

/* 仅由 netTask 调用（独占 SPI1 与 W5500）。 */
void GatewayOta_Init(void);
void GatewayOta_PollConfirm(uint8_t network_ready);
void GatewayOta_Service(uint8_t network_ready);

/* 供 gateway_command.c 触发 OTA 与查询版本状态。 */
uint8_t GatewayOta_Request(uint16_t port);
uint16_t GatewayOta_FormatVersion(char *reply, size_t capacity);

#endif /* GATEWAY_OTA_H */
