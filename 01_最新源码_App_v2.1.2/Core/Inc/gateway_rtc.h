#ifndef GATEWAY_RTC_H
#define GATEWAY_RTC_H

#include <stdint.h>

#define GATEWAY_RTC_UTC_MIN 1735689600UL /* 2025-01-01 00:00:00 UTC */
#define GATEWAY_RTC_UTC_MAX 4102444799UL /* 2099-12-31 23:59:59 UTC */

typedef struct
{
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    uint8_t weekday; /* 1=Mon .. 7=Sun */
} GatewayDateTime;

typedef enum
{
    GATEWAY_RST_UNKNOWN = 0,
    GATEWAY_RST_IWDG    = 1,
    GATEWAY_RST_WWDG    = 2,
    GATEWAY_RST_SOFT    = 3,
    GATEWAY_RST_POR     = 4,
    GATEWAY_RST_BOR     = 5,
    GATEWAY_RST_LPWR    = 6,
    GATEWAY_RST_PIN     = 7
} GatewayResetCode;

typedef struct
{
    uint8_t lse_ready;
    uint8_t time_valid;
    uint8_t restored_from_vbat;
    uint8_t last_reset_code;
    uint16_t boot_count;
    uint16_t iwdg_reset_count;
    uint32_t utc_sec;
    uint32_t bdcr;
} GatewayRtcStatus;

void GatewayRtc_Init(void);
uint8_t GatewayRtc_InitSync(void);
uint8_t GatewayRtc_GetUtc(uint32_t *utc_sec);
uint8_t GatewayRtc_SetUtc(uint32_t utc_sec);
void GatewayRtc_UtcToDateTime(uint32_t utc_sec, GatewayDateTime *dt);
uint32_t GatewayRtc_DateTimeToUtc(const GatewayDateTime *dt);
void GatewayRtc_RecordReset(GatewayResetCode cause);
GatewayRtcStatus GatewayRtc_GetStatus(void);
uint32_t GatewayRtc_GetLastSdSeq(void);
void GatewayRtc_SetLastSdSeq(uint32_t seq);

#endif /* GATEWAY_RTC_H */
