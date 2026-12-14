#ifndef GATEWAY_MQTT_H
#define GATEWAY_MQTT_H

#include <stdint.h>

/* 由网络任务定期调用，完成连接、收发和待发记录确认。 */
void MQTT_Service(void);
/* 若当前 MQTT 会话已就绪，在 Socket1 上以 QoS0 发布状态回复文本。 */
uint8_t MQTT_PublishStatus(const char *text);

#endif
