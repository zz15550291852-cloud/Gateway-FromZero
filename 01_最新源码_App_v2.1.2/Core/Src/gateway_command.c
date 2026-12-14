/* TCP 和 MQTT 共用的命令解析、参数校验和回复。 */
#include "gateway_command.h"
#include "gateway_ota.h"
#include "gateway_rtc.h"
#include "gateway_sd.h"
#include "ota_shared.h"
#include "sample_task.h"
#include <stdio.h>
#include <string.h>

static uint16_t FormatStatus(char *reply, size_t capacity)
{
    /* 只在复制快照时暂停任务切换，格式化和网络发送都在恢复后执行。 */
    GatewayStatus status = Sample_GetStatus();
    GatewayRtcStatus rtc = GatewayRtc_GetStatus();

    const char *mode = status.manual ? "MANUAL" : "AUTO";
    int length;
    if (!status.sampled)
    {
        length = snprintf(reply, capacity, "STATUS sensor=NOT_READY");
    }
    else if (status.sample.valid)
    {
        length = snprintf(reply, capacity,
            "STATUS sensor=OK hum_x10=%u temp_x10=%ld relay=%d mode=%s",
            (unsigned int)status.sample.humidity_x10,
            (long)status.sample.temperature_x10, status.relay, mode);
    }
    else
    {
        length = snprintf(reply, capacity,
            "STATUS sensor=ERROR relay=%d mode=%s", status.relay, mode);
    }

    if (length <= 0 || (size_t)length >= capacity)
    {
        return 0;
    }
    const char *rtc_str = !rtc.lse_ready ? "LSE_FAIL" : (rtc.time_valid ? "OK" : "UNSYNC");
    GatewaySdSnapshot sd = GatewaySd_GetSnapshot();
    size_t remaining = capacity - (size_t)length;
    int suffix = snprintf(reply + length, remaining,
        " period_ms=%lu on_x10=%ld off_x10=%ld rtc=%s utc=%lu boots=%u iwdg=%u sd=%s\r\n",
        (unsigned long)status.period_ms,
        (long)status.thresholds.on_x10, (long)status.thresholds.off_x10,
        rtc_str, (unsigned long)rtc.utc_sec,
        (unsigned int)rtc.boot_count, (unsigned int)rtc.iwdg_reset_count,
        GatewaySd_StateName(sd.state));
    return suffix > 0 && (size_t)suffix < remaining ? (uint16_t)(length + suffix) : 0;
}

static uint16_t FormatSdStatus(char *reply, size_t capacity)
{
    GatewaySdSnapshot sd = GatewaySd_GetSnapshot();
    int size = snprintf(reply, capacity,
        "SD state=%s clk=%u arch_id=%lu pend=%lu gap=%lu trunc=%lu ioerr=%lu free_mb=%lu\r\n",
        GatewaySd_StateName(sd.state), (unsigned int)sd.clock_ok,
        (unsigned long)sd.archived_id, (unsigned long)sd.sd_pending,
        (unsigned long)sd.sd_gap_count, (unsigned long)sd.truncations,
        (unsigned long)sd.io_errors, (unsigned long)sd.free_mb);
    return size > 0 && (size_t)size < capacity ? (uint16_t)size : 0U;
}

static uint16_t FormatTimeStatus(char *reply, size_t capacity)
{
    GatewayRtcStatus rtc = GatewayRtc_GetStatus();
    int size = snprintf(reply, capacity,
        "TIME utc=%lu valid=%u lse=%u vbat=%u boots=%u iwdg=%u bdcr=0x%08lX\r\n",
        (unsigned long)rtc.utc_sec, (unsigned int)rtc.time_valid,
        (unsigned int)rtc.lse_ready, (unsigned int)rtc.restored_from_vbat,
        (unsigned int)rtc.boot_count, (unsigned int)rtc.iwdg_reset_count,
        (unsigned long)rtc.bdcr);
    return size > 0 && (size_t)size < capacity ? (uint16_t)size : 0U;
}

static uint16_t ParseTimeCommand(const uint8_t *digits, size_t length,
                                 char *reply, size_t capacity)
{
    uint64_t unix_sec = 0ULL;
    uint8_t valid_digits = (length >= 1U && length <= 12U) ? 1U : 0U;
    for (size_t i = 0U; valid_digits && i < length; ++i)
    {
        if (digits[i] < '0' || digits[i] > '9')
        {
            valid_digits = 0U;
            break;
        }
        unix_sec = unix_sec * 10ULL + (uint64_t)(digits[i] - '0');
    }

    int size;
    if (!valid_digits ||
        unix_sec < (uint64_t)GATEWAY_RTC_UTC_MIN ||
        unix_sec > (uint64_t)GATEWAY_RTC_UTC_MAX)
    {
        size = snprintf(reply, capacity, "TIME result=INVALID range=2025-2099\r\n");
    }
    else if (GatewayRtc_SetUtc((uint32_t)unix_sec))
    {
        uint32_t now_utc = 0U;
        (void)GatewayRtc_GetUtc(&now_utc);
        size = snprintf(reply, capacity, "TIME result=OK utc=%lu valid=1\r\n",
                        (unsigned long)now_utc);
    }
    else
    {
        GatewayRtcStatus rtc = GatewayRtc_GetStatus();
        size = snprintf(reply, capacity, "TIME result=%s\r\n",
                        !rtc.lse_ready ? "LSE_FAIL" : "FAIL");
    }
    return size > 0 && (size_t)size < capacity ? (uint16_t)size : 0U;
}

/* TCP 和 MQTT 共用参数校验与采集任务交接，各自发送执行结果。 */
static uint16_t SetSamplePeriod(const uint8_t *digits, size_t length,
                                char *reply, size_t capacity)
{
    uint32_t period_ms = 0;
    int size;
    /* 最多读五位十进制数字，先校验整个参数，再通知采集任务。 */
    if (length >= 4 && length <= 5)
    {
        for (size_t i = 0; i < length; ++i)
        {
            if (digits[i] < '0' || digits[i] > '9')
            {
                period_ms = 0;
                break;
            }
            period_ms = period_ms * 10U + (uint32_t)(digits[i] - '0');
        }
    }
    if (period_ms < SAMPLE_PERIOD_MIN_MS || period_ms > SAMPLE_PERIOD_MAX_MS)
    {
        size = snprintf(reply, capacity, "PERIOD result=INVALID range_ms=1000-10000\r\n");
    }
    else
    {
        if (Sample_SetPeriod(period_ms))
        {
            size = snprintf(reply, capacity, "PERIOD result=OK period_ms=%lu\r\n",
                            (unsigned long)period_ms);
        }
        else
        {
            size = snprintf(reply, capacity, "PERIOD result=FAIL\r\n");
        }
    }
    return size > 0 && (size_t)size < capacity ? (uint16_t)size : 0;
}

static uint8_t ParseThreshold(const uint8_t *text, size_t length, int32_t *value)
{
    uint8_t negative = length > 0 && text[0] == '-';
    size_t first_digit = negative;
    if (length <= first_digit || length - first_digit > 3U)
    {
        return 0;
    }

    int32_t number = 0;
    for (size_t i = first_digit; i < length; ++i)
    {
        if (text[i] < '0' || text[i] > '9')
        {
            return 0;
        }
        number = number * 10 + (int32_t)(text[i] - '0');
    }
    *value = negative ? -number : number;
    return *value >= TEMP_THRESHOLD_MIN_X10 && *value <= TEMP_THRESHOLD_MAX_X10;
}

static uint16_t SetThresholds(const uint8_t *text, size_t length,
                              char *reply, size_t capacity)
{
    const uint8_t *separator = memchr(text, ' ', length);
    RelayThresholds thresholds;
    int size;
    if (separator == NULL ||
        !ParseThreshold(text, (size_t)(separator - text), &thresholds.on_x10) ||
        !ParseThreshold(separator + 1, length - (size_t)(separator + 1 - text),
                        &thresholds.off_x10) ||
        thresholds.on_x10 <= thresholds.off_x10)
    {
        size = snprintf(reply, capacity,
                        "THRESH result=INVALID range_x10=-400..800 require=on>off\r\n");
    }
    else
    {
        /* 两个值作为一组交给采集任务，避免使用一新一旧的阈值。 */
        if (Sample_SetThresholds(thresholds))
        {
            size = snprintf(reply, capacity, "THRESH result=OK on_x10=%ld off_x10=%ld\r\n",
                            (long)thresholds.on_x10, (long)thresholds.off_x10);
        }
        else
        {
            size = snprintf(reply, capacity, "THRESH result=FAIL\r\n");
        }
    }
    return size > 0 && (size_t)size < capacity ? (uint16_t)size : 0;
}

static uint16_t ParseOtaCommand(const uint8_t *text, size_t length,
                                char *reply, size_t capacity)
{
    uint32_t port = OTA_NET_DEFAULT_PORT;
    if (length > 4U)
    {
        size_t pos = 4U;
        if (pos >= length || length - pos > 5U)
        {
            int n = snprintf(reply, capacity, "OTA result=INVALID_PORT\r\n");
            return (n > 0 && (size_t)n < capacity) ? (uint16_t)n : 0U;
        }
        port = 0U;
        for (; pos < length; ++pos)
        {
            if (text[pos] < '0' || text[pos] > '9')
            {
                port = 0U;
                break;
            }
            port = port * 10U + (uint32_t)(text[pos] - '0');
        }
        if (port == 0U || port > 65535U)
        {
            int n = snprintf(reply, capacity, "OTA result=INVALID_PORT\r\n");
            return (n > 0 && (size_t)n < capacity) ? (uint16_t)n : 0U;
        }
    }
    (void)GatewayOta_Request((uint16_t)port);
    int size = snprintf(reply, capacity, "OTA result=START port=%lu\r\n", (unsigned long)port);
    return (size > 0 && (size_t)size < capacity) ? (uint16_t)size : 0U;
}

/* 两种连接共用命令处理，回复再从收到命令的连接发出。 */
uint16_t ExecuteGatewayCommand(const uint8_t *text, size_t length,
                                      char *reply, size_t capacity)
{
    if (length == 6 && memcmp(text, "STATUS", 6) == 0)
    {
        return FormatStatus(reply, capacity);
    }
    if (length == 7 && memcmp(text, "VERSION", 7) == 0)
    {
        return GatewayOta_FormatVersion(reply, capacity);
    }
    if (length == 2 && memcmp(text, "SD", 2) == 0)
    {
        return FormatSdStatus(reply, capacity);
    }
    if (length == 4 && memcmp(text, "TIME", 4) == 0)
    {
        return FormatTimeStatus(reply, capacity);
    }
    if (length >= 5 && memcmp(text, "TIME ", 5) == 0)
    {
        return ParseTimeCommand(text + 5, length - 5, reply, capacity);
    }
    if (length == 3 && memcmp(text, "OTA", 3) == 0)
    {
        return ParseOtaCommand(text, length, reply, capacity);
    }
    if (length >= 4 && memcmp(text, "OTA ", 4) == 0)
    {
        return ParseOtaCommand(text, length, reply, capacity);
    }
    if (length >= 7 && memcmp(text, "PERIOD ", 7) == 0)
    {
        return SetSamplePeriod(text + 7, length - 7, reply, capacity);
    }
    if (length >= 7 && memcmp(text, "THRESH ", 7) == 0)
    {
        return SetThresholds(text + 7, length - 7, reply, capacity);
    }

    SampleRelayMode request;
    const char *action;
    if (length == 8 && memcmp(text, "RELAY ON", 8) == 0)
    {
        request = SAMPLE_RELAY_ON;
        action = "ON";
    }
    else if (length == 9 && memcmp(text, "RELAY OFF", 9) == 0)
    {
        request = SAMPLE_RELAY_OFF;
        action = "OFF";
    }
    else if (length == 10 && memcmp(text, "RELAY AUTO", 10) == 0)
    {
        request = SAMPLE_RELAY_AUTO;
        action = "AUTO";
    }
    else
    {
        return 0;
    }

    uint8_t success = Sample_SetRelayMode(request);
    int size = snprintf(reply, capacity, "RELAY %s result=%s\r\n",
        action, success ? "OK" : "FAIL");
    return size > 0 && (size_t)size < capacity ? (uint16_t)size : 0;
}
