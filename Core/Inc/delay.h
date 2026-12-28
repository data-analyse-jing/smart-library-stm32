#ifndef __DELAY_H
#define __DELAY_H

#include "stm32f1xx_hal.h"
#include <stdint.h>

/*
 * 兼容正点原子 LCD 驱动里的 delay_ms/delay_us 接口。
 * delay_ms 直接使用 HAL 的 SysTick 延时。
 * delay_us 使用 Cortex-M3 的 DWT 周期计数器，避免占用定时器。
 */

static inline void delay_init(uint32_t system_clock_mhz)
{
    (void)system_clock_mhz;

    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

static inline void delay_ms(uint32_t ms)
{
    HAL_Delay(ms);
}

static inline void delay_us(uint32_t us)
{
    uint32_t start = DWT->CYCCNT;
    uint32_t cycles = us * (SystemCoreClock / 1000000U);

    while ((DWT->CYCCNT - start) < cycles)
    {
        /* 等待指定 CPU 周期数 */
    }
}

#endif /* __DELAY_H */
