#ifndef __RTC_CLOCK_H
#define __RTC_CLOCK_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"
#include <stddef.h>

/*
 * 返回值：
 * 0 = LSE 32.768 kHz 外部晶振；
 * 1 = LSE 失败后使用 HSE/128（运行时可用，主电源断开后不能靠该时钟继续走时）；
 * 2 = RTC 初始化失败。
 */
uint8_t rtc_clock_init(void);

/* 返回本地墙钟秒数（本工程按编译时间初始化，不做时区转换）。 */
uint32_t rtc_clock_now(void);

/* 运行时设置本地墙钟秒基准，并写入 BKP；成功返回 1，参数非法或 RTC 未就绪返回 0。 */
uint8_t rtc_clock_set_epoch(uint32_t local_epoch);

/* 格式化为 YYYY-MM-DD HH:MM:SS；buffer 至少 20 字节，建议 24 字节。 */
void rtc_clock_format(char *buffer, size_t buffer_size, uint32_t local_seconds);

#ifdef __cplusplus
}
#endif

#endif /* __RTC_CLOCK_H */
