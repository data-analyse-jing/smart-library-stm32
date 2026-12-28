#include "beep.h"
#include "stm32f1xx_hal.h"

#define BEEP_GPIO_PORT GPIOB
#define BEEP_GPIO_PIN GPIO_PIN_8

void beep_init(void)
{
    GPIO_InitTypeDef gpio;

    __HAL_RCC_GPIOB_CLK_ENABLE();

    HAL_GPIO_WritePin(BEEP_GPIO_PORT, BEEP_GPIO_PIN, GPIO_PIN_RESET);
    gpio.Pin = BEEP_GPIO_PIN;
    gpio.Mode = GPIO_MODE_OUTPUT_PP;
    gpio.Pull = GPIO_NOPULL;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(BEEP_GPIO_PORT, &gpio);
}

static void beep_pulse(uint16_t on_ms, uint16_t gap_ms)
{
    HAL_GPIO_WritePin(BEEP_GPIO_PORT, BEEP_GPIO_PIN, GPIO_PIN_SET);
    HAL_Delay(on_ms);
    HAL_GPIO_WritePin(BEEP_GPIO_PORT, BEEP_GPIO_PIN, GPIO_PIN_RESET);
    if (gap_ms > 0U)
    {
        HAL_Delay(gap_ms);
    }
}

void beep_ok(void)
{
    beep_pulse(80U, 0U);
}

void beep_reject(void)
{
    beep_pulse(80U, 80U);
    beep_pulse(80U, 0U);
}

void beep_warn(void)
{
    beep_pulse(80U, 80U);
    beep_pulse(80U, 80U);
    beep_pulse(80U, 0U);
}

void beep_long(void)
{
    beep_pulse(400U, 0U);
}