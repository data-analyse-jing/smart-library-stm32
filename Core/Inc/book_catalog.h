#ifndef __BOOK_CATALOG_H
#define __BOOK_CATALOG_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"

#define BOOK_CATALOG_MAX_ITEMS 6U
#define BOOK_CATALOG_ID_LEN 12U
#define BOOK_CATALOG_TITLE_LEN 48U
#define BOOK_CATALOG_PINYIN_LEN 40U
#define BOOK_CATALOG_INITIALS_LEN 20U
#define BOOK_CATALOG_AUTHOR_LEN 24U
#define BOOK_CATALOG_CALL_NO_LEN 20U
#define BOOK_CATALOG_SHELF_LEN 12U
#define BOOK_CATALOG_NAV_LEN 48U

/*
 * 书目档案是只读演示数据，不进入借阅 Flash Blob。
 * 架位口径为“最近一次上架/归还记录中的架位”，不是实时定位。
 */
typedef struct
{
    char book_id[BOOK_CATALOG_ID_LEN];
    char title[BOOK_CATALOG_TITLE_LEN];
    char pinyin[BOOK_CATALOG_PINYIN_LEN];
    char initials[BOOK_CATALOG_INITIALS_LEN];
    char author[BOOK_CATALOG_AUTHOR_LEN];
    char call_no[BOOK_CATALOG_CALL_NO_LEN];
    char shelf_code[BOOK_CATALOG_SHELF_LEN];
    char nav_path[BOOK_CATALOG_NAV_LEN];
} book_catalog_item_t;

uint8_t book_catalog_count(void);
const book_catalog_item_t *book_catalog_get(uint8_t index);
const book_catalog_item_t *book_catalog_find_by_id(const char *book_id);

/*
 * 按书号、索书号、拼音全拼、首字母、作者或中文书名做包含匹配。
 * 命中结果按书目表原始顺序写入 output，返回命中数量；output 可为 NULL。
 */
uint8_t book_catalog_search(const char *keyword,
                           const book_catalog_item_t **output,
                           uint8_t max_output);

#ifdef __cplusplus
}
#endif

#endif /* __BOOK_CATALOG_H */
