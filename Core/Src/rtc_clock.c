#include "rtc_clock.h"
#include <stdio.h>

/*
 * 寄存器依据：
 * - RCC_BDCR 的 LSEON/LSERDY/RTCSEL/RTCEN/BDRST：STM32F103 参考手册 RCC 备份域控制寄存器。
 * - RTC_CRL 的 RSF/CNF/RTOFF：STM32F103 参考手册 RTC 控制寄存器；ST AN2821 给出同一配置顺序。
 * - 32.768 kHz 时 PRL=32767，因为实际计数频率 = RTCCLK/(PRL+1)。
 */

#define RTC_BACKUP_MAGIC 0xA53CU
#define RTC_LSE_TIMEOUT_MS 3000U
#define RTC_READY_TIMEOUT_MS 3000U

/* 2023-01-01 00:00:00 到 2035-01-01 00:00:00，用于识别备份寄存器中的合理初值。 */
#define RTC_EPOCH_MIN 1672531200U
#define RTC_EPOCH_MAX 2051222400U

static uint32_t s_epoch_base = 0U;
static uint8_t s_ready = 0U;
static uint8_t s_source = 2U;

static uint8_t rtc_wait_rtoff(void)
{
    uint32_t start = HAL_GetTick();

    while ((RTC->CRL & RTC_CRL_RTOFF) == 0U)
    {
        if ((HAL_GetTick() - start) > RTC_READY_TIMEOUT_MS)
        {
            return 0U;
        }
    }

    return 1U;
}

static uint8_t rtc_wait_rsf(void)
{
    uint32_t start;

    if (rtc_wait_rtoff() == 0U)
    {
        return 0U;
    }

    RTC->CRL &= ~RTC_CRL_RSF;
    start = HAL_GetTick();

    while ((RTC->CRL & RTC_CRL_RSF) == 0U)
    {
        if ((HAL_GetTick() - start) > RTC_READY_TIMEOUT_MS)
        {
            return 0U;
        }
    }

    return rtc_wait_rtoff();
}

static uint8_t rtc_enter_config(void)
{
    if (rtc_wait_rtoff() == 0U)
    {
        return 0U;
    }

    RTC->CRL |= RTC_CRL_CNF;
    return 1U;
}

static uint8_t rtc_exit_config(void)
{
    RTC->CRL &= ~RTC_CRL_CNF;
    return rtc_wait_rtoff();
}

static uint32_t rtc_read_counter_raw(void)
{
    uint16_t low;
    uint16_t high;

    /* F1 的 CNTL/CNTH 是两个 16 位寄存器，先读 CNTL 以锁存高半字。 */
    low = (uint16_t)RTC->CNTL;
    high = (uint16_t)RTC->CNTH;
    return (uint32_t)(((uint32_t)high << 16) | low);
}

static void backup_write_base(uint32_t epoch_base)
{
    BKP->DR1 = RTC_BACKUP_MAGIC;
    BKP->DR2 = (uint16_t)(epoch_base & 0xFFFFU);
    BKP->DR3 = (uint16_t)((epoch_base >> 16) & 0xFFFFU);
}

static uint32_t backup_read_base(void)
{
    uint32_t epoch_base;

    epoch_base = (uint32_t)(uint16_t)BKP->DR2;
    epoch_base |= (uint32_t)((uint16_t)BKP->DR3) << 16;
    return epoch_base;
}

static uint8_t is_leap_year(uint32_t year)
{
    return (((year % 4U) == 0U) &&
            (((year % 100U) != 0U) || ((year % 400U) == 0U))) ? 1U : 0U;
}

static uint32_t days_in_year(uint32_t year)
{
    return (is_leap_year(year) != 0U) ? 366U : 365U;
}

static uint32_t days_in_month(uint32_t year, uint32_t month)
{
    static const uint8_t days[12] =
    {
        31U, 28U, 31U, 30U, 31U, 30U,
        31U, 31U, 30U, 31U, 30U, 31U
    };

    if ((month == 2U) && (is_leap_year(year) != 0U))
    {
        return 29U;
    }

    return days[month - 1U];
}

static uint32_t build_local_epoch(void)
{
    static const char month_names[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *date_text = __DATE__;
    const char *time_text = __TIME__;
    uint32_t year;
    uint32_t month = 1U;
    uint32_t day;
    uint32_t hour;
    uint32_t minute;
    uint32_t second;
    uint32_t days = 0U;
    uint32_t y;
    uint32_t m;

    year = (uint32_t)((date_text[7] - '0') * 1000 +
                      (date_text[8] - '0') * 100 +
                      (date_text[9] - '0') * 10 +
                      (date_text[10] - '0'));

    for (m = 1U; m <= 12U; m++)
    {
        uint32_t offset = (m - 1U) * 3U;
        if ((date_text[0] == month_names[offset]) &&
            (date_text[1] == month_names[offset + 1U]) &&
            (date_text[2] == month_names[offset + 2U]))
        {
            month = m;
            break;
        }
    }

    day = (uint32_t)((date_text[4] == ' ' ? 0 : (date_text[4] - '0') * 10) +
                     (date_text[5] - '0'));
    hour = (uint32_t)((time_text[0] - '0') * 10 + (time_text[1] - '0'));
    minute = (uint32_t)((time_text[3] - '0') * 10 + (time_text[4] - '0'));
    second = (uint32_t)((time_text[6] - '0') * 10 + (time_text[7] - '0'));

    for (y = 1970U; y < year; y++)
    {
        days += days_in_year(y);
    }

    for (m = 1U; m < month; m++)
    {
        days += days_in_month(year, m);
    }

    days += day - 1U;

    return (days * 86400U) + (hour * 3600U) + (minute * 60U) + second;
}

static uint8_t rtc_clock_configure(uint32_t rtcsel, uint32_t prescaler)
{
    uint32_t start;

    /* 切换 RTC 时钟源前必须复位备份域；调用方负责先确认所选振荡器稳定。 */
    RCC->BDCR = RCC_BDCR_BDRST;
    RCC->BDCR = 0U;

    if (rtcsel == RCC_BDCR_RTCSEL_LSE)
    {
        RCC->BDCR = RCC_BDCR_LSEON;
        start = HAL_GetTick();
        while ((RCC->BDCR & RCC_BDCR_LSERDY) == 0U)
        {
            if ((HAL_GetTick() - start) > RTC_LSE_TIMEOUT_MS)
            {
                return 0U;
            }
        }
    }
    else
    {
        RCC->CR |= RCC_CR_HSEON;
        start = HAL_GetTick();
        while ((RCC->CR & RCC_CR_HSERDY) == 0U)
        {
            if ((HAL_GetTick() - start) > RTC_LSE_TIMEOUT_MS)
            {
                return 0U;
            }
        }
    }

    RCC->BDCR |= rtcsel;
    RCC->BDCR |= RCC_BDCR_RTCEN;

    if (rtc_wait_rsf() == 0U)
    {
        return 0U;
    }

    if (rtc_enter_config() == 0U)
    {
        return 0U;
    }

    RTC->PRLH = (prescaler >> 16) & 0x000FU;
    RTC->PRLL = prescaler & 0xFFFFU;
    RTC->CNTH = 0U;
    RTC->CNTL = 0U;

    if (rtc_exit_config() == 0U)
    {
        return 0U;
    }

    return 1U;
}

static uint8_t backup_config_is_valid(uint32_t *selected_source)
{
    uint32_t bdcr = RCC->BDCR;
    uint32_t epoch_base;

    if ((BKP->DR1 != RTC_BACKUP_MAGIC) || ((bdcr & RCC_BDCR_RTCEN) == 0U))
    {
        return 0U;
    }

    epoch_base = backup_read_base();
    if ((epoch_base < RTC_EPOCH_MIN) || (epoch_base > RTC_EPOCH_MAX))
    {
        return 0U;
    }

    if (((bdcr & RCC_BDCR_RTCSEL) == RCC_BDCR_RTCSEL_LSE) &&
        ((bdcr & RCC_BDCR_LSERDY) != 0U))
    {
        *selected_source = 0U;
        return 1U;
    }

    if (((bdcr & RCC_BDCR_RTCSEL) == RCC_BDCR_RTCSEL_HSE) &&
        ((RCC->CR & RCC_CR_HSERDY) != 0U))
    {
        *selected_source = 1U;
        return 1U;
    }

    return 0U;
}

uint8_t rtc_clock_init(void)
{
    uint32_t selected_source = 2U;

    RCC->APB1ENR |= RCC_APB1ENR_PWREN | RCC_APB1ENR_BKPEN;
    PWR->CR |= PWR_CR_DBP;

    if (backup_config_is_valid(&selected_source) != 0U)
    {
        if (rtc_wait_rsf() != 0U)
        {
            s_epoch_base = backup_read_base();
            s_source = (uint8_t)selected_source;
            s_ready = 1U;
            return s_source;
        }
    }

    /* 首次使用、备份域掉电或 LSE 失效：用编译时间作为本地初始时间。 */
    s_epoch_base = build_local_epoch();

    if (rtc_clock_configure(RCC_BDCR_RTCSEL_LSE, 32767U) != 0U)
    {
        s_source = 0U;
    }
    else if (rtc_clock_configure(RCC_BDCR_RTCSEL_HSE, 62499U) != 0U)
    {
        /* HSE=8 MHz，HSE/128=62.5 kHz，PRL=62499 得到 1 Hz。 */
        s_source = 1U;
    }
    else
    {
        s_ready = 0U;
        s_source = 2U;
        return s_source;
    }

    backup_write_base(s_epoch_base);
    s_ready = 1U;
    return s_source;
}

uint32_t rtc_clock_now(void)
{
    if (s_ready == 0U)
    {
        return 0U;
    }

    return s_epoch_base + rtc_read_counter_raw();
}

uint8_t rtc_clock_set_epoch(uint32_t local_epoch)
{
    uint32_t counter;

    if ((s_ready == 0U) ||
        (local_epoch < RTC_EPOCH_MIN) ||
        (local_epoch > RTC_EPOCH_MAX))
    {
        return 0U;
    }

    counter = rtc_read_counter_raw();
    if (local_epoch < counter)
    {
        return 0U;
    }

    /*
     * RTC 计数器仍按 1 Hz 连续走时，只修改“墙钟基准 = 目标时间 - 当前计数值”。
     * BKP 写入不需要让 RTC 进入 CNF 配置模式；DBP 已在初始化时打开。
     */
    s_epoch_base = local_epoch - counter;
    backup_write_base(s_epoch_base);
    return 1U;
}

void rtc_clock_format(char *buffer, size_t buffer_size, uint32_t local_seconds)
{
    uint32_t days;
    uint32_t seconds_in_day;
    uint32_t year = 1970U;
    uint32_t month = 1U;
    uint32_t day;
    uint32_t hour;
    uint32_t minute;
    uint32_t second;

    if ((buffer == 0) || (buffer_size < 20U))
    {
        return;
    }

    days = local_seconds / 86400U;
    seconds_in_day = local_seconds % 86400U;
    hour = seconds_in_day / 3600U;
    minute = (seconds_in_day % 3600U) / 60U;
    second = seconds_in_day % 60U;

    while (days >= days_in_year(year))
    {
        days -= days_in_year(year);
        year++;
    }

    while (days >= days_in_month(year, month))
    {
        days -= days_in_month(year, month);
        month++;
    }

    day = days + 1U;

    (void)snprintf(buffer,
                   buffer_size,
                   "%04lu-%02lu-%02lu %02lu:%02lu:%02lu",
                   (unsigned long)year,
                   (unsigned long)month,
                   (unsigned long)day,
                   (unsigned long)hour,
                   (unsigned long)minute,
                   (unsigned long)second);
}
