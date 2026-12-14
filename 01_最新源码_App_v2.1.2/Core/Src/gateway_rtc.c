/* 独立 LSE + 硬件 RTC 驱动、ES0182 §2.9.2 跨秒重读及 BKP 故障黑匣子。 */
#include "gateway_rtc.h"
#include "main.h"
#include "cmsis_os.h"

#define GATEWAY_RTC_MAGIC       0x32F2A501UL
#define GATEWAY_BKP_MAGIC       0xB4C7U
#define GATEWAY_LSE_TIMEOUT_MS  5000U
#define GATEWAY_RTC_SYNC_MS     200U
#define GATEWAY_RTC_INIT_MS     200U
#define GATEWAY_DBP_TIMEOUT_MS  100U

extern IWDG_HandleTypeDef hiwdg;

static GatewayRtcStatus rtc_state;
static osMutexId_t rtc_mutex;

static inline uint32_t Rtc_EnterCritical(int32_t *prev_lock)
{
    if (osKernelGetState() == osKernelRunning)
    {
        *prev_lock = osKernelLock();
        return 1U;
    }
    *prev_lock = 0;
    return 0U;
}

static inline void Rtc_LeaveCritical(uint32_t locked, int32_t prev_lock)
{
    if (locked)
    {
        (void)osKernelRestoreLock(prev_lock);
    }
}

static uint8_t Rtc_LockHw(void)
{
    if (osKernelGetState() == osKernelRunning && rtc_mutex != NULL)
    {
        return osMutexAcquire(rtc_mutex, 1000U) == osOK ? 1U : 0U;
    }
    return 1U;
}

static void Rtc_UnlockHw(void)
{
    if (osKernelGetState() == osKernelRunning && rtc_mutex != NULL)
    {
        (void)osMutexRelease(rtc_mutex);
    }
}

static uint8_t Rtc_BinToBcd2(uint8_t value)
{
    return (uint8_t)(((value / 10U) << 4) | (value % 10U));
}

static uint8_t Rtc_Bcd2ToBin(uint8_t bcd)
{
    return (uint8_t)(((bcd >> 4) * 10U) + (bcd & 0x0FU));
}

static uint8_t Rtc_CalcBkpChecksum(uint8_t reset_code, uint16_t boot_count, uint16_t iwdg_count)
{
    uint32_t sum = ((uint32_t)GATEWAY_BKP_MAGIC >> 8) ^ (GATEWAY_BKP_MAGIC & 0xFFU) ^
                   (uint32_t)reset_code ^
                   (boot_count >> 8) ^ (boot_count & 0xFFU) ^
                   (iwdg_count >> 8) ^ (iwdg_count & 0xFFU) ^ 0x5AU;
    return (uint8_t)(sum & 0xFFU);
}

static uint8_t Rtc_WaitForSynchro(void)
{
    RTC->WPR = 0xCAU;
    RTC->WPR = 0x53U;
    RTC->ISR &= ~RTC_ISR_RSF;
    uint32_t start = HAL_GetTick();
    uint8_t ok = 0U;
    while ((uint32_t)(HAL_GetTick() - start) < GATEWAY_RTC_SYNC_MS)
    {
        if (RTC->ISR & RTC_ISR_RSF)
        {
            ok = 1U;
            break;
        }
    }
    RTC->WPR = 0xFFU;
    return ok;
}

static uint8_t Rtc_ReadRawUtc(uint32_t *utc_sec)
{
    if (!rtc_state.lse_ready || (RCC->BDCR & RCC_BDCR_RTCEN) == 0U)
    {
        return 0U;
    }

    for (uint8_t attempt = 0U; attempt < 3U; ++attempt)
    {
        uint32_t ssr1 = RTC->SSR;
        uint32_t tr1 = RTC->TR;
        uint32_t dr1 = RTC->DR; /* 必须读 DR 以解锁影子寄存器 */
        uint32_t ssr2 = RTC->SSR;
        (void)RTC->DR;          /* 解除 ssr2 读取导致的影子寄存器再锁定 */
        if (ssr1 != ssr2)
        {
            continue;
        }

        GatewayDateTime dt;
        dt.year = (uint16_t)(2000U + Rtc_Bcd2ToBin((uint8_t)((dr1 >> RTC_DR_YU_Pos) & 0xFFU)));
        dt.month = Rtc_Bcd2ToBin((uint8_t)((dr1 >> RTC_DR_MU_Pos) & 0x1FU));
        dt.day = Rtc_Bcd2ToBin((uint8_t)((dr1 >> RTC_DR_DU_Pos) & 0x3FU));
        dt.weekday = (uint8_t)((dr1 >> RTC_DR_WDU_Pos) & 0x07U);
        dt.hour = Rtc_Bcd2ToBin((uint8_t)((tr1 >> RTC_TR_HU_Pos) & 0x3FU));
        dt.minute = Rtc_Bcd2ToBin((uint8_t)((tr1 >> RTC_TR_MNU_Pos) & 0x7FU));
        dt.second = Rtc_Bcd2ToBin((uint8_t)((tr1 >> RTC_TR_SU_Pos) & 0x7FU));

        if (dt.month < 1U || dt.month > 12U || dt.day < 1U || dt.day > 31U ||
            dt.hour > 23U || dt.minute > 59U || dt.second > 59U)
        {
            return 0U;
        }
        *utc_sec = GatewayRtc_DateTimeToUtc(&dt);
        return 1U;
    }
    return 0U;
}

static uint8_t Rtc_EnableBackupAccess(void)
{
    __HAL_RCC_PWR_CLK_ENABLE();
    if ((PWR->CR & PWR_CR_DBP) == 0U)
    {
        SET_BIT(PWR->CR, PWR_CR_DBP);
        uint32_t start = HAL_GetTick();
        while ((PWR->CR & PWR_CR_DBP) == 0U)
        {
            if ((uint32_t)(HAL_GetTick() - start) >= GATEWAY_DBP_TIMEOUT_MS)
            {
                return 0U;
            }
        }
    }
    return 1U;
}

static uint8_t Rtc_WaitLseReady(void)
{
    RCC->BDCR |= RCC_BDCR_LSEON;
    uint32_t start = HAL_GetTick();
    while ((RCC->BDCR & RCC_BDCR_LSERDY) == 0U)
    {
        (void)HAL_IWDG_Refresh(&hiwdg);
        if ((uint32_t)(HAL_GetTick() - start) >= GATEWAY_LSE_TIMEOUT_MS)
        {
            return 0U;
        }
    }
    return 1U;
}

static uint8_t Rtc_ProgramPrescalerAndFormat(void)
{
    RTC->WPR = 0xCAU;
    RTC->WPR = 0x53U;
    RTC->ISR |= RTC_ISR_INIT;

    uint32_t start = HAL_GetTick();
    while ((RTC->ISR & RTC_ISR_INITF) == 0U)
    {
        if ((uint32_t)(HAL_GetTick() - start) >= GATEWAY_RTC_INIT_MS)
        {
            RTC->ISR &= ~RTC_ISR_INIT;
            RTC->WPR = 0xFFU;
            return 0U;
        }
    }

    RTC->CR &= ~(RTC_CR_FMT | RTC_CR_BYPSHAD);
    /* RM0090 要求分两次写入 RTC_PRER 以配置同步与异步预分频（32768 Hz -> 1 Hz）。 */
    RTC->PRER = 255UL;
    RTC->PRER = (127UL << RTC_PRER_PREDIV_A_Pos) | 255UL;
    RTC->ISR &= ~RTC_ISR_INIT;
    RTC->WPR = 0xFFU;
    return Rtc_WaitForSynchro();
}

static void Rtc_FinishLseBind(void)
{
    if (!Rtc_EnableBackupAccess())
    {
        return;
    }
    rtc_state.lse_ready = 1U;

    uint32_t rtcsel = RCC->BDCR & RCC_BDCR_RTCSEL_Msk;
    uint32_t rtcen = RCC->BDCR & RCC_BDCR_RTCEN;
    if (rtcsel == RCC_BDCR_RTCSEL_0 && rtcen != 0U)
    {
        /* 备份域已有 LSE + RTC，零触碰 RTCSEL 与日历，防止误清 CR1220 维持的时间。 */
        if (Rtc_WaitForSynchro() && RTC->BKP0R == GATEWAY_RTC_MAGIC)
        {
            uint32_t utc = 0U;
            if (Rtc_ReadRawUtc(&utc) && utc >= GATEWAY_RTC_UTC_MIN && utc <= GATEWAY_RTC_UTC_MAX)
            {
                rtc_state.time_valid = 1U;
                rtc_state.restored_from_vbat = 1U;
                rtc_state.utc_sec = utc;
                return;
            }
        }
        (void)Rtc_ProgramPrescalerAndFormat();
        return;
    }

    /* 首次上电或原先选中了非 LSE 时钟源时，先重置备份域再切到 LSE。 */
    if (rtcsel != 0U)
    {
        RCC->BDCR |= RCC_BDCR_BDRST;
        __DSB();
        RCC->BDCR &= ~RCC_BDCR_BDRST;
        if (!Rtc_WaitLseReady())
        {
            rtc_state.lse_ready = 0U;
            return;
        }
    }

    RCC->BDCR = (RCC->BDCR & ~RCC_BDCR_RTCSEL_Msk) | RCC_BDCR_RTCSEL_0 | RCC_BDCR_RTCEN;
    (void)Rtc_ProgramPrescalerAndFormat();
}

void GatewayRtc_Init(void)
{
    rtc_state = (GatewayRtcStatus){0};
    if (!Rtc_EnableBackupAccess())
    {
        return;
    }
    if (!Rtc_WaitLseReady())
    {
        /* 严格遵循 V2 规范：超时仅置 lse_ready=0，保留 LSEON=1 观察，绝不回退到 LSI。 */
        return;
    }
    Rtc_FinishLseBind();
}

uint8_t GatewayRtc_InitSync(void)
{
    if (rtc_mutex == NULL)
    {
        static const osMutexAttr_t attr = {
            .name = "rtcMtx",
            .attr_bits = osMutexPrioInherit
        };
        rtc_mutex = osMutexNew(&attr);
    }
    return rtc_mutex != NULL ? 1U : 0U;
}

uint8_t GatewayRtc_GetUtc(uint32_t *utc_sec)
{
    if (!Rtc_LockHw())
    {
        if (utc_sec != NULL) *utc_sec = 0U;
        return 0U;
    }

    int32_t lock = 0;
    uint32_t locked = Rtc_EnterCritical(&lock);
    uint8_t lse_ready = rtc_state.lse_ready;
    uint8_t time_valid = rtc_state.time_valid;
    Rtc_LeaveCritical(locked, lock);

    uint8_t valid = 0U;
    uint32_t utc = 0U;
    if (lse_ready && time_valid && Rtc_ReadRawUtc(&utc) &&
        utc >= GATEWAY_RTC_UTC_MIN && utc <= GATEWAY_RTC_UTC_MAX)
    {
        locked = Rtc_EnterCritical(&lock);
        rtc_state.utc_sec = utc;
        Rtc_LeaveCritical(locked, lock);
        valid = 1U;
    }
    if (utc_sec != NULL)
    {
        *utc_sec = utc;
    }

    Rtc_UnlockHw();
    return valid;
}

uint8_t GatewayRtc_SetUtc(uint32_t utc_sec)
{
    if (utc_sec < GATEWAY_RTC_UTC_MIN || utc_sec > GATEWAY_RTC_UTC_MAX)
    {
        return 0U;
    }

    GatewayDateTime dt;
    GatewayRtc_UtcToDateTime(utc_sec, &dt);
    if (dt.year < 2000U || dt.year > 2099U || dt.weekday < 1U || dt.weekday > 7U)
    {
        return 0U;
    }

    if (!Rtc_LockHw())
    {
        return 0U;
    }

    int32_t lock = 0;
    uint32_t locked = Rtc_EnterCritical(&lock);
    uint8_t lse_ready = rtc_state.lse_ready;
    Rtc_LeaveCritical(locked, lock);

    if (!lse_ready && (RCC->BDCR & RCC_BDCR_LSERDY) != 0U)
    {
        Rtc_FinishLseBind();
        locked = Rtc_EnterCritical(&lock);
        lse_ready = rtc_state.lse_ready;
        Rtc_LeaveCritical(locked, lock);
    }
    if (!lse_ready)
    {
        Rtc_UnlockHw();
        return 0U;
    }

    if (!Rtc_EnableBackupAccess())
    {
        Rtc_UnlockHw();
        return 0U;
    }

    /* 写入新日历前先原子撤销有效标记，若中途失败绝不残留旧有效假象。 */
    RTC->BKP0R = 0UL;
    locked = Rtc_EnterCritical(&lock);
    rtc_state.time_valid = 0U;
    rtc_state.utc_sec = 0U;
    Rtc_LeaveCritical(locked, lock);

    RTC->WPR = 0xCAU;
    RTC->WPR = 0x53U;
    RTC->ISR |= RTC_ISR_INIT;

    uint32_t start = HAL_GetTick();
    while ((RTC->ISR & RTC_ISR_INITF) == 0U)
    {
        if ((uint32_t)(HAL_GetTick() - start) >= GATEWAY_RTC_INIT_MS)
        {
            RTC->ISR &= ~RTC_ISR_INIT;
            RTC->WPR = 0xFFU;
            Rtc_UnlockHw();
            return 0U;
        }
    }

    RTC->CR &= ~(RTC_CR_FMT | RTC_CR_BYPSHAD);
    RTC->PRER = 255UL;
    RTC->PRER = (127UL << RTC_PRER_PREDIV_A_Pos) | 255UL;

    uint32_t tr = ((uint32_t)Rtc_BinToBcd2(dt.hour) << RTC_TR_HU_Pos) |
                  ((uint32_t)Rtc_BinToBcd2(dt.minute) << RTC_TR_MNU_Pos) |
                  ((uint32_t)Rtc_BinToBcd2(dt.second) << RTC_TR_SU_Pos);
    uint32_t dr = ((uint32_t)Rtc_BinToBcd2((uint8_t)(dt.year - 2000U)) << RTC_DR_YU_Pos) |
                  ((uint32_t)(dt.weekday & 0x07U) << RTC_DR_WDU_Pos) |
                  ((uint32_t)Rtc_BinToBcd2(dt.month) << RTC_DR_MU_Pos) |
                  ((uint32_t)Rtc_BinToBcd2(dt.day) << RTC_DR_DU_Pos);
    RTC->TR = tr;
    RTC->DR = dr;

    RTC->ISR &= ~RTC_ISR_INIT;
    RTC->WPR = 0xFFU;

    uint8_t ok = 0U;
    uint32_t verify_utc = 0U;
    if (Rtc_WaitForSynchro() && Rtc_ReadRawUtc(&verify_utc))
    {
        uint32_t diff = verify_utc >= utc_sec ? (verify_utc - utc_sec) : (utc_sec - verify_utc);
        if (diff <= 2U)
        {
            RTC->BKP0R = GATEWAY_RTC_MAGIC;
            locked = Rtc_EnterCritical(&lock);
            rtc_state.time_valid = 1U;
            rtc_state.utc_sec = verify_utc;
            Rtc_LeaveCritical(locked, lock);
            ok = 1U;
        }
    }

    Rtc_UnlockHw();
    return ok;
}

void GatewayRtc_UtcToDateTime(uint32_t utc_sec, GatewayDateTime *dt)
{
    if (dt == NULL)
    {
        return;
    }

    uint32_t days = utc_sec / 86400UL;
    uint32_t rem = utc_sec % 86400UL;
    dt->hour = (uint8_t)(rem / 3600UL);
    rem %= 3600UL;
    dt->minute = (uint8_t)(rem / 60UL);
    dt->second = (uint8_t)(rem % 60UL);
    dt->weekday = (uint8_t)(((days + 3UL) % 7UL) + 1UL); /* 1970-01-01 为周四 (4) */

    int64_t z = (int64_t)days + 719468LL;
    int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    uint32_t doe = (uint32_t)(z - era * 146097LL);
    uint32_t yoe = (doe - doe / 1460UL + doe / 36524UL - doe / 146096UL) / 365UL;
    int64_t y = (int64_t)yoe + era * 400LL;
    uint32_t doy = doe - (365UL * yoe + yoe / 4UL - yoe / 100UL);
    uint32_t mp = (5UL * doy + 2UL) / 153UL;
    uint32_t d = doy - (153UL * mp + 2UL) / 5UL + 1UL;
    uint32_t m = mp + (mp < 10UL ? 3UL : (uint32_t)-9);
    y += (m <= 2UL) ? 1LL : 0LL;

    dt->year = (uint16_t)y;
    dt->month = (uint8_t)m;
    dt->day = (uint8_t)d;
}

uint32_t GatewayRtc_DateTimeToUtc(const GatewayDateTime *dt)
{
    if (dt == NULL)
    {
        return 0U;
    }

    int64_t y = (int64_t)dt->year - (dt->month <= 2U ? 1LL : 0LL);
    int64_t era = (y >= 0 ? y : y - 399LL) / 400LL;
    uint32_t yoe = (uint32_t)(y - era * 400LL);
    uint32_t m_adj = (uint32_t)(dt->month + (dt->month > 2U ? -3 : 9));
    uint32_t doy = (153UL * m_adj + 2UL) / 5UL + dt->day - 1UL;
    uint32_t doe = yoe * 365UL + yoe / 4UL - yoe / 100UL + doy;
    int64_t days = era * 146097LL + (int64_t)doe - 719468LL;
    if (days < 0)
    {
        return 0U;
    }
    return (uint32_t)((uint64_t)days * 86400ULL +
                      (uint64_t)dt->hour * 3600ULL +
                      (uint64_t)dt->minute * 60ULL +
                      (uint64_t)dt->second);
}

void GatewayRtc_RecordReset(GatewayResetCode cause)
{
    HAL_PWR_EnableBkUpAccess();

    uint32_t bkp1 = RTC->BKP1R;
    uint32_t bkp2 = RTC->BKP2R;
    uint16_t magic = (uint16_t)(bkp2 >> 16);
    uint8_t prev_cause = (uint8_t)((bkp2 >> 8) & 0xFFU);
    uint8_t prev_cksum = (uint8_t)(bkp2 & 0xFFU);
    uint16_t prev_boots = (uint16_t)(bkp1 >> 16);
    uint16_t prev_iwdg = (uint16_t)(bkp1 & 0xFFFFU);

    uint16_t boot_count = 0U;
    uint16_t iwdg_count = 0U;
    if (magic == GATEWAY_BKP_MAGIC &&
        prev_cksum == Rtc_CalcBkpChecksum(prev_cause, prev_boots, prev_iwdg))
    {
        boot_count = prev_boots;
        iwdg_count = prev_iwdg;
    }

    if (boot_count < 0xFFFFU)
    {
        ++boot_count;
    }
    if (cause == GATEWAY_RST_IWDG && iwdg_count < 0xFFFFU)
    {
        ++iwdg_count;
    }

    uint8_t new_cksum = Rtc_CalcBkpChecksum((uint8_t)cause, boot_count, iwdg_count);
    RTC->BKP1R = ((uint32_t)boot_count << 16) | (uint32_t)iwdg_count;
    RTC->BKP2R = ((uint32_t)GATEWAY_BKP_MAGIC << 16) |
                 ((uint32_t)((uint8_t)cause) << 8) |
                 (uint32_t)new_cksum;

    rtc_state.last_reset_code = (uint8_t)cause;
    rtc_state.boot_count = boot_count;
    rtc_state.iwdg_reset_count = iwdg_count;
}

GatewayRtcStatus GatewayRtc_GetStatus(void)
{
    int32_t lock = 0;
    uint32_t locked = 0U;
    GatewayRtcStatus snap;

    if (!Rtc_LockHw())
    {
        locked = Rtc_EnterCritical(&lock);
        snap = rtc_state;
        Rtc_LeaveCritical(locked, lock);
        snap.bdcr = RCC->BDCR;
        return snap;
    }

    locked = Rtc_EnterCritical(&lock);
    uint8_t lse_ready = rtc_state.lse_ready;
    Rtc_LeaveCritical(locked, lock);

    if (!lse_ready && (RCC->BDCR & RCC_BDCR_LSERDY) != 0U)
    {
        Rtc_FinishLseBind();
    }

    locked = Rtc_EnterCritical(&lock);
    snap = rtc_state;
    Rtc_LeaveCritical(locked, lock);

    snap.bdcr = RCC->BDCR;
    uint32_t utc = 0U;
    if (snap.lse_ready && snap.time_valid && Rtc_ReadRawUtc(&utc) &&
        utc >= GATEWAY_RTC_UTC_MIN && utc <= GATEWAY_RTC_UTC_MAX)
    {
        snap.utc_sec = utc;
        locked = Rtc_EnterCritical(&lock);
        rtc_state.utc_sec = utc;
        Rtc_LeaveCritical(locked, lock);
    }

    Rtc_UnlockHw();
    return snap;
}

uint32_t GatewayRtc_GetLastSdSeq(void)
{
    return RTC->BKP3R;
}

void GatewayRtc_SetLastSdSeq(uint32_t seq)
{
    if (!Rtc_LockHw())
    {
        return;
    }
    if (Rtc_EnableBackupAccess())
    {
        RTC->BKP3R = seq;
    }
    Rtc_UnlockHw();
}
