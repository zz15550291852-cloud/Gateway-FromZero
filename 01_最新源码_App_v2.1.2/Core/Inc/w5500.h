#ifndef W5500_H
#define W5500_H

#include <stdint.h>

/* Socket0 对应直连 TCP，Socket1 对应 MQTT。仅网络任务调用。 */
void W5500_SelectSocket(uint8_t socket);
uint8_t W5500_Probe(void);
uint8_t W5500_ReadLink(uint8_t *up);
uint8_t W5500_TCPConnect(uint16_t destination_port);
uint8_t W5500_CheckConnection(void);
uint8_t W5500_TCPSend(const uint8_t *data, uint16_t length);
uint8_t W5500_TCPReadBytes(uint8_t bytes[32], uint16_t *count);
uint8_t W5500_TCPReadCommandBytes(uint8_t bytes[32], uint16_t *count);
void W5500_TCPClose(void);

#endif
