#ifndef SOFT_TIMER_H
#define SOFT_TIMER_H

#include <stdint.h>

/* 无符号相对差值软定时器，免疫 HAL_GetTick() 24.86 天符号位与 49.71 天溢出绕回。 */
typedef struct
{
    uint8_t active;
    uint32_t start_ms;
    uint32_t duration_ms;
} SoftTimer;

static inline void SoftTimer_Start(SoftTimer *timer, uint32_t now_ms, uint32_t duration_ms)
{
    timer->start_ms = now_ms;
    timer->duration_ms = duration_ms;
    timer->active = (duration_ms > 0U) ? 1U : 0U;
}

static inline void SoftTimer_Stop(SoftTimer *timer)
{
    timer->active = 0U;
}

static inline uint8_t SoftTimer_IsRunning(SoftTimer *timer, uint32_t now_ms)
{
    if (!timer->active)
    {
        return 0U;
    }
    if ((uint32_t)(now_ms - timer->start_ms) >= timer->duration_ms)
    {
        timer->active = 0U;
        return 0U;
    }
    return 1U;
}

static inline uint8_t SoftTimer_HasExpired(SoftTimer *timer, uint32_t now_ms)
{
    if (!timer->active)
    {
        return 0U;
    }
    if ((uint32_t)(now_ms - timer->start_ms) >= timer->duration_ms)
    {
        timer->active = 0U;
        return 1U;
    }
    return 0U;
}

#endif /* SOFT_TIMER_H */
