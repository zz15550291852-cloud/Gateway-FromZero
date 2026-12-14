/* MQTT 会话、上下行消息和 Flash 补传确认。 */
#include "gateway_mqtt.h"
#include "soft_timer.h"
#include "uart_log.h"
#include "flash_log.h"
#include "w5500.h"
#include "gateway_command.h"
#include "gateway_diagnostics.h"
#include "main.h"
#include "cmsis_os.h"
#include <stdio.h>
#include <string.h>

/* MQTT 3.1.1：Socket1、Clean Session。采集上报用 QoS1，控制回复用 QoS0。
 * 原 TCP 上位机仍使用 Socket0。以下函数只由 netTask 调用。 */
typedef struct
{
    uint8_t connected;
    uint8_t ping_pending;
    uint8_t subscribed;
    uint8_t header;
    uint8_t length_bytes;
    uint8_t reading_body;
    uint32_t remaining;
    uint32_t received;
    uint8_t body[96];
    uint32_t last_tx_ms;
    uint32_t ping_ms;
    SoftTimer retry_timer;
    uint16_t pending_id;
    uint16_t last_id;
    uint32_t pending_ms;
    uint32_t pending_sequence;
    uint16_t pending_slot;
    uint8_t broker_ack;
    uint8_t viewer_ack;
} MqttSession;

static MqttSession mqtt_session;

static void MQTT_ConfirmCachedSample(void)
{
    if (mqtt_session.pending_id && mqtt_session.broker_ack && mqtt_session.viewer_ack &&
        FlashLog_Acknowledge(mqtt_session.pending_slot))
    {
        mqtt_session.pending_id = 0;
    }
}

static uint8_t MQTT_Publish(const char *topic, const char *payload,
                            uint16_t length, uint16_t packet_id);

static const char *MQTT_HandlePacket(void)
{
    const uint8_t *body = mqtt_session.body;
    uint32_t length = mqtt_session.remaining;
    switch (mqtt_session.header)
    {
        case 0x20: /* CONNACK */
            if (mqtt_session.connected || length != 2 || body[0]) return "invalid_connack";
            if (body[1]) return "connack_refused";
            mqtt_session.connected = 1;
            return NULL;
        case 0x90: /* SUBACK：确认订阅编号1，QoS0 */
            if (!mqtt_session.connected || mqtt_session.subscribed ||
                length != 3 || body[0] || body[1] != 1 || body[2]) return "invalid_suback";
            mqtt_session.subscribed = 1;
            return NULL;
        case 0xD0: /* PINGRESP */
            if (length != 0) return "invalid_pingresp";
            if (!mqtt_session.ping_pending) return NULL; /* 忽略迟到心跳应答 */
            mqtt_session.ping_pending = 0;
            return NULL;
        case 0x40: /* PUBACK：Broker 已收，继续等待窗口确认 */
        {
            if (length != 2) return "invalid_puback";
            uint16_t ack_id = (uint16_t)(((uint16_t)body[0] << 8) | body[1]);
            if (!mqtt_session.pending_id || ack_id != mqtt_session.pending_id)
            {
                char message[64];
                int size = snprintf(message, sizeof(message),
                    "MQTT ignored stale PUBACK id=%u expected=%u\r\n",
                    (unsigned int)ack_id, (unsigned int)mqtt_session.pending_id);
                if (size > 0 && (size_t)size < sizeof(message))
                {
                    Log_Transmit((const uint8_t *)message, (uint16_t)size, 100);
                }
                return NULL;
            }
            mqtt_session.broker_ack = 1;
            return NULL;
        }
        case 0x31: /* 忽略订阅时转发的旧保留消息 */
            return mqtt_session.connected ? NULL : "publish_before_connack";
        case 0x30: /* QoS0 PUBLISH */
        {
            static const uint8_t topic[] = "\x00\x09" "gw/01/cmd";
            const size_t topic_size = sizeof(topic) - 1;
            if (!mqtt_session.connected) return "publish_before_connack";
            if (length < topic_size || length > sizeof(mqtt_session.body) ||
                memcmp(body, topic, topic_size) != 0)
            {
                return NULL;
            }
            const uint8_t *command = body + topic_size;
            size_t command_length = length - topic_size;
            if (command_length >= 4 && memcmp(command, "ACK ", 4) == 0)
            {
                char expected[16];
                int size = snprintf(expected, sizeof(expected), "ACK %lu",
                                    (unsigned long)mqtt_session.pending_sequence);
                if (mqtt_session.pending_id && size > 0 && size < (int)sizeof(expected) &&
                    command_length == (size_t)size && memcmp(command, expected, (size_t)size) == 0)
                {
                    mqtt_session.viewer_ack = 1;
                }
                return NULL;
            }
            char reply[192];
            uint16_t size = ExecuteGatewayCommand(command, command_length, reply, sizeof(reply));
            return size == 0 || MQTT_Publish("gw/01/status", reply, size, 0)
                ? NULL : "status_send_failed";
        }
        default:
            return "unexpected_mqtt_packet";
    }
}

/* 保留解析进度，处理 TCP 拆包和粘包。过长的数据体只消费字节，不写越界。 */
static const char *MQTT_ReadReplies(void)
{
    for (uint8_t round = 0; round < 4U; ++round)
    {
        uint8_t bytes[32];
        uint16_t count;
        if (!W5500_TCPReadBytes(bytes, &count)) return "tcp_read_failed";
        if (count == 0) break;
        for (uint16_t i = 0; i < count; ++i)
        {
            uint8_t byte = bytes[i];
            if (mqtt_session.header == 0)
            {
                if (byte == 0) return "invalid_mqtt_header";
                mqtt_session.header = byte;
                mqtt_session.length_bytes = 0;
                mqtt_session.reading_body = 0;
                mqtt_session.remaining = 0;
                mqtt_session.received = 0;
                continue;
            }
            if (!mqtt_session.reading_body)
            {
                mqtt_session.remaining |= (uint32_t)(byte & 0x7FU) << (7U * mqtt_session.length_bytes);
                ++mqtt_session.length_bytes;
                if (byte & 0x80U)
                {
                    if (mqtt_session.length_bytes == 4) return "invalid_mqtt_length";
                    continue;
                }
                mqtt_session.reading_body = 1;
            }
            else
            {
                if (mqtt_session.received < sizeof(mqtt_session.body))
                {
                    mqtt_session.body[mqtt_session.received] = byte;
                }
                ++mqtt_session.received;
            }
            if (mqtt_session.received == mqtt_session.remaining)
            {
                const char *failure = MQTT_HandlePacket();
                if (failure != NULL) return failure;
                mqtt_session.header = 0;
            }
        }
    }
    return NULL;
}

static const char *MQTT_Connect(void)
{
    if (!W5500_TCPConnect(1883)) return "tcp_connect_failed";
    /* MQTT协议名、版本4、Clean Session、Keep Alive=30秒、Client ID。 */
    static const uint8_t connect_packet[] = {
        0x10, 0x13, 0x00, 0x04, 'M', 'Q', 'T', 'T',
        0x04, 0x02, 0x00, 0x1E,
        0x00, 0x07, 'f', '4', '0', '7', '-', '0', '1'
    };
    static const uint8_t subscribe_packet[] = "\x82\x0E\x00\x01\x00\x09" "gw/01/cmd" "\x00";
    uint8_t subscribe_sent = 0;
    if (!W5500_TCPSend(connect_packet, sizeof(connect_packet))) return "connect_send_failed";
    uint32_t start = HAL_GetTick();
    while ((uint32_t)(HAL_GetTick() - start) < 2000U)
    {
        if (!W5500_CheckConnection()) return "tcp_disconnected";
        const char *failure = MQTT_ReadReplies();
        if (failure != NULL) return failure;
        if (mqtt_session.connected && !subscribe_sent)
        {
            if (!W5500_TCPSend(subscribe_packet, sizeof(subscribe_packet) - 1)) return "subscribe_send_failed";
            subscribe_sent = 1;
        }
        if (mqtt_session.subscribed)
        {
            mqtt_session.last_tx_ms = HAL_GetTick();
            GatewayDiagnostics_SetMqtt(1U, NULL);
            static const uint8_t message[] = "MQTT connected 192.168.10.100:1883\r\n";
            Log_Transmit(message, sizeof(message) - 1, 100);
            return NULL;
        }
        osDelay(10);
    }
    return subscribe_sent ? "suback_timeout" : "connack_timeout";
}

static uint8_t MQTT_Publish(const char *topic, const char *payload,
                            uint16_t length, uint16_t packet_id)
{
    uint8_t packet[256];
    size_t topic_length = strlen(topic);
    size_t body_length = 2U + topic_length + length + (packet_id ? 2U : 0U);
    if (topic_length > 255 || body_length > sizeof(packet) - 3U) return 0;
    uint16_t remaining = (uint16_t)body_length;
    uint16_t position = 0;
    packet[position++] = packet_id ? 0x32 : 0x30; /* PUBLISH，不保留 */
    uint16_t encoded = remaining;
    do
    {
        uint8_t digit = (uint8_t)(encoded % 128U);
        encoded /= 128U;
        packet[position++] = (uint8_t)(digit | (encoded ? 0x80U : 0));
    } while (encoded);
    packet[position++] = 0;
    packet[position++] = (uint8_t)topic_length;
    memcpy(packet + position, topic, topic_length);
    position += (uint16_t)topic_length;
    if (packet_id)
    {
        packet[position++] = (uint8_t)(packet_id >> 8);
        packet[position++] = (uint8_t)packet_id;
    }
    memcpy(packet + position, payload, length);
    position += length;
    if (!W5500_TCPSend(packet, position)) return 0;
    mqtt_session.last_tx_ms = HAL_GetTick();
    return 1;
}

/* 每次只发送队首的一条，等 Broker 和接收窗口都确认后再发送下一条。 */
static const char *MQTT_SendCachedSample(void)
{
    FlashLogRecord entry;
    FlashLogReadResult result = FlashLog_ReadOldest(&entry);
    if (result == FLASH_LOG_READ_EMPTY) return NULL;
    if (result != FLASH_LOG_READ_READY) return "flash_read_failed";
    uint32_t age = entry.recovered ? 0U : HAL_GetTick() - entry.sample.created_ms;
    char payload[224];
    int length = snprintf(payload, sizeof(payload),
        "seq=%lu utc=%lu tv=%u age_ms=%lu queue_drop=%lu cache_drop=%lu replay=%u %.127s",
        (unsigned long)entry.id, (unsigned long)entry.sample.unix_time,
        (unsigned int)entry.sample.time_valid, (unsigned long)age,
        (unsigned long)entry.sample.queue_dropped, (unsigned long)entry.cache_dropped,
        (unsigned int)entry.recovered, entry.sample.text);
    if (length <= 0 || length >= (int)sizeof(payload)) return "telemetry_format_failed";
    if (++mqtt_session.last_id == 0) ++mqtt_session.last_id;
    uint16_t id = mqtt_session.last_id;
    if (!MQTT_Publish("gw/01/telemetry", payload, (uint16_t)length, id)) return "telemetry_send_failed";
    mqtt_session.pending_id = id;
    mqtt_session.pending_sequence = entry.id;
    mqtt_session.pending_slot = entry.slot;
    mqtt_session.pending_ms = HAL_GetTick();
    mqtt_session.broker_ack = 0;
    mqtt_session.viewer_ack = 0;
    return NULL;
}

/* 退出时切回 Socket0，供可选的直连 TCP 使用。 */
void MQTT_Service(void)
{
    W5500_SelectSocket(1);
    const char *failure = NULL;
    uint32_t now = HAL_GetTick();
    if (!mqtt_session.connected && !SoftTimer_IsRunning(&mqtt_session.retry_timer, now))
    {
        failure = MQTT_Connect();
    }
    if (failure == NULL && mqtt_session.connected)
    {
        failure = W5500_CheckConnection() ? MQTT_ReadReplies() : "tcp_disconnected";
        if (failure == NULL) MQTT_ConfirmCachedSample();
        now = HAL_GetTick();
        if (failure == NULL && mqtt_session.ping_pending &&
            (uint32_t)(now - mqtt_session.ping_ms) >= 5000U)
        {
            failure = "pingresp_timeout";
        }
        if (failure == NULL && mqtt_session.pending_id &&
            !(mqtt_session.broker_ack && mqtt_session.viewer_ack) &&
            (uint32_t)(now - mqtt_session.pending_ms) >= 5000U)
        {
            if (mqtt_session.broker_ack)
            {
                char message[96];
                int length = snprintf(message, sizeof(message),
                    "MQTT resend reason=viewer_ack_timeout seq=%lu\r\n",
                    (unsigned long)mqtt_session.pending_sequence);
                if (length > 0 && (size_t)length < sizeof(message))
                {
                    Log_Transmit((const uint8_t *)message, (uint16_t)length, 100);
                }
                GatewayDiagnostics_SetMqtt(1U, "viewer_ack_timeout");
                /* 保持连接，重发尚未得到电脑窗口确认的记录。 */
                mqtt_session.pending_id = 0;
            }
            else
            {
                failure = "broker_ack_timeout";
            }
        }
        if (failure == NULL && !mqtt_session.ping_pending &&
            (uint32_t)(now - mqtt_session.last_tx_ms) >= 10000U)
        {
            static const uint8_t ping[] = {0xC0, 0x00};
            if (W5500_TCPSend(ping, sizeof(ping)))
            {
                mqtt_session.ping_pending = 1;
            }
            else
            {
                failure = "ping_send_failed";
            }
            mqtt_session.ping_ms = HAL_GetTick();
            mqtt_session.last_tx_ms = mqtt_session.ping_ms;
        }
        if (failure == NULL && !mqtt_session.pending_id)
        {
            failure = MQTT_SendCachedSample();
        }
    }
    if (failure != NULL)
    {
        char message[112];
        int length = snprintf(message, sizeof(message),
            "MQTT retry in 5s reason=%s seq=%lu packet_id=%u\r\n",
            failure, mqtt_session.pending_id ? (unsigned long)mqtt_session.pending_sequence : 0UL,
            (unsigned int)mqtt_session.pending_id);
        GatewayDiagnostics_SetMqtt(0U, failure);
        mqtt_session = (MqttSession){0};
        W5500_TCPClose();
        SoftTimer_Start(&mqtt_session.retry_timer, HAL_GetTick(), 5000U);
        if (length > 0 && (size_t)length < sizeof(message))
        {
            Log_Transmit((const uint8_t *)message, (uint16_t)length, 100);
        }
    }
    W5500_SelectSocket(0);
}

uint8_t MQTT_PublishStatus(const char *text)
{
    if (!mqtt_session.connected || text == NULL)
    {
        return 0U;
    }
    size_t len = strlen(text);
    if (len == 0U || len > 200U)
    {
        return 0U;
    }
    return MQTT_Publish("gw/01/status", text, (uint16_t)len, 0U);
}
