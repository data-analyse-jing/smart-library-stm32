#ifndef __SDCARD_H
#define __SDCARD_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"

/*
 * 精英板板载 TF 卡槽（SDIO 4-bit：PC8~PC12 + PD2）+ FatFs 文件系统接口。
 * 说明：
 * - 函数名中的 filename 必须是 FAT 8.3 大写短文件名，例如 "LIBLOG.TXT"；
 *   内部自动加 "0:" 盘符前缀，不递归创建目录。
 * - 所有写操作只在主循环上下文调用，不在中断中调用。
 * - 返回值：1 成功，0 失败。
 */
uint8_t sdcard_init(void);
uint8_t sdcard_is_ready(void);
const char *sdcard_state_text(void);
void sdcard_print_status(void);

uint8_t sdcard_append_line(const char *filename, const char *line);
uint8_t sdcard_write_text(const char *filename, const char *text);
uint8_t sdcard_read_text(const char *filename,
                         char *buffer,
                         uint32_t capacity,
                         uint32_t *read_len);
void sdcard_list_files(void);
uint8_t sdcard_selftest(void);

#ifdef __cplusplus
}
#endif

#endif /* __SDCARD_H */