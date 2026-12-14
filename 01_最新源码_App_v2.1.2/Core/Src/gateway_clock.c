/* 独立开启 HSE (8 MHz) -> 主 PLL (M=4, N=96, P=4, Q=4 -> 48 MHz) 专供 SDIO，不切 SYSCLK。 */
#include "gateway_clock.h"
#include "main.h"

#define CLOCK_HSE_TIMEOUT_MS 200U
#define CLOCK_PLL_TIMEOUT_MS 200U
#define SDIO_PLLCFGR_TARGET  (RCC_PLLCFGR_PLLSRC_HSE |          \
                              (4UL << RCC_PLLCFGR_PLLM_Pos) |   \
                              (96UL << RCC_PLLCFGR_PLLN_Pos) |  \
                              (1UL << RCC_PLLCFGR_PLLP_Pos) |   \
                              (4UL << RCC_PLLCFGR_PLLQ_Pos))
#define SDIO_PLLCFGR_MASK    (RCC_PLLCFGR_PLLSRC_Msk | RCC_PLLCFGR_PLLM_Msk | \
                              RCC_PLLCFGR_PLLN_Msk | RCC_PLLCFGR_PLLP_Msk |   \
                              RCC_PLLCFGR_PLLQ_Msk)

extern IWDG_HandleTypeDef hiwdg;

static uint8_t sd_clock_ok;

uint8_t GatewayClock_InitSdio48MHz(void)
{
    sd_clock_ok = 0U;

    /* 若已有相同 HSE PLL 正在运行，直接复用。 */
    if ((RCC->CR & (RCC_CR_HSERDY | RCC_CR_PLLRDY)) == (RCC_CR_HSERDY | RCC_CR_PLLRDY) &&
        (RCC->PLLCFGR & SDIO_PLLCFGR_MASK) == SDIO_PLLCFGR_TARGET)
    {
        sd_clock_ok = 1U;
        return 1U;
    }

    SET_BIT(RCC->CR, RCC_CR_HSEON);
    uint32_t start = HAL_GetTick();
    while ((RCC->CR & RCC_CR_HSERDY) == 0U)
    {
        (void)HAL_IWDG_Refresh(&hiwdg);
        if ((uint32_t)(HAL_GetTick() - start) >= CLOCK_HSE_TIMEOUT_MS)
        {
            return 0U;
        }
    }

    /* 保持 SYSCLK = HSI 16 MHz，关闭 PLL 再重配 48 MHz PLLQ。 */
    if ((RCC->CR & RCC_CR_PLLON) != 0U)
    {
        CLEAR_BIT(RCC->CR, RCC_CR_PLLON);
        start = HAL_GetTick();
        while ((RCC->CR & RCC_CR_PLLRDY) != 0U)
        {
            if ((uint32_t)(HAL_GetTick() - start) >= CLOCK_PLL_TIMEOUT_MS)
            {
                return 0U;
            }
        }
    }

    MODIFY_REG(RCC->PLLCFGR, SDIO_PLLCFGR_MASK, SDIO_PLLCFGR_TARGET);
    SET_BIT(RCC->CR, RCC_CR_PLLON);
    start = HAL_GetTick();
    while ((RCC->CR & RCC_CR_PLLRDY) == 0U)
    {
        (void)HAL_IWDG_Refresh(&hiwdg);
        if ((uint32_t)(HAL_GetTick() - start) >= CLOCK_PLL_TIMEOUT_MS)
        {
            CLEAR_BIT(RCC->CR, RCC_CR_PLLON);
            return 0U;
        }
    }

    sd_clock_ok = 1U;
    return 1U;
}

uint8_t GatewayClock_IsSdio48MHzReady(void)
{
    return sd_clock_ok &&
           ((RCC->CR & (RCC_CR_HSERDY | RCC_CR_PLLRDY)) == (RCC_CR_HSERDY | RCC_CR_PLLRDY));
}
