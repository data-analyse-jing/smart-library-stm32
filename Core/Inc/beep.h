#ifndef __BEEP_H
#define __BEEP_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*
 * 声光执行机构：正点原子精英板板载蜂鸣器接 PB8（高电平发声）。
 * 借还结果用不同提示音区分：成功 1 短响、拒绝 2 短响、异常/逾期 3 短响、告警长响。
 * 与 LED0（PB5，主循环心跳/联网指示）配合构成“声 + 光”反馈，替代未接入的物理闸机。
 */

void beep_init(void);
void beep_ok(void);
void beep_reject(void);
void beep_warn(void);
void beep_long(void);

#ifdef __cplusplus
}
#endif

#endif /* __BEEP_H */