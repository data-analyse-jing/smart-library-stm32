#include "book_catalog.h"
#include <string.h>

/*
 * 六本演示书的静态书目档案。
 * 书号与 loan_service.c 中已经板测的六张图书 UID 一一对应；
 * 书名、作者、索书号和架位是课程演示数据，后续可替换为 SD 卡或 Flash 书目区。
 */
static const book_catalog_item_t s_book_catalog[BOOK_CATALOG_MAX_ITEMS] =
{
    {
        "B000001",
        "数据结构(C语言版)",
        "SHUJUJIEGOU",
        "SJJG",
        "YANWEIMIN",
        "TP311.12/12",
        "A-3-12",
        "前行第3排,左转至A架"
    },
    {
        "B000002",
        "STM32单片机应用基础",
        "STM32DANPIANJIYINGYONGJICHU",
        "STM32DPJYYJC",
        "QUWEI",
        "TP368.1/452",
        "B-2-08",
        "前行至第2排,右侧B架"
    },
    {
        "B000003",
        "ARM嵌入式原理及应用",
        "ARMQIANRUSHIYUANLIJIYINGYONG",
        "ARMQRSYLJYY",
        "HUANGKEYA",
        "TP332/218",
        "B-3-15",
        "前行至第3排,左转B架"
    },
    {
        "B000004",
        "计算机网络",
        "JISUANJIWANGLUO",
        "JSJWL",
        "XIEXIREN",
        "TP393/67",
        "C-1-03",
        "进门右侧C架第1层"
    },
    {
        "B000005",
        "操作系统概念",
        "CAOZUOXITONGGAINIAN",
        "CZXTGN",
        "ABRAHAM",
        "TP316/90",
        "A-2-20",
        "前行第2排,A架尽头"
    },
    {
        "B000006",
        "RFID原理与应用",
        "RFIDYUANLIYUYINGYONG",
        "RFIDYLYYY",
        "DANXIAOLI",
        "TP391.4/36",
        "D-1-06",
        "进门左转D架第1层"
    }
};

static char catalog_ascii_upper(char value)
{
    if ((value >= 'a') && (value <= 'z'))
    {
        return (char)(value - ('a' - 'A'));
    }
    return value;
}

/*
 * 大小写不敏感的包含匹配。
 * 对大于 127 的 UTF-8 字节不做转换，因此中文按原始字节子串匹配。
 */
static uint8_t catalog_contains(const char *haystack, const char *needle)
{
    const char *hay_index;

    if ((haystack == 0) || (needle == 0))
    {
        return 0U;
    }

    if (*needle == '\0')
    {
        return 1U;
    }

    for (hay_index = haystack; *hay_index != '\0'; hay_index++)
    {
        const char *hay_cursor = hay_index;
        const char *needle_cursor = needle;

        while ((*hay_cursor != '\0') && (*needle_cursor != '\0') &&
               (catalog_ascii_upper(*hay_cursor) ==
                catalog_ascii_upper(*needle_cursor)))
        {
            hay_cursor++;
            needle_cursor++;
        }

        if (*needle_cursor == '\0')
        {
            return 1U;
        }
    }

    return 0U;
}

uint8_t book_catalog_count(void)
{
    return BOOK_CATALOG_MAX_ITEMS;
}

const book_catalog_item_t *book_catalog_get(uint8_t index)
{
    if (index >= BOOK_CATALOG_MAX_ITEMS)
    {
        return 0;
    }

    return &s_book_catalog[index];
}

const book_catalog_item_t *book_catalog_find_by_id(const char *book_id)
{
    uint8_t index;

    if (book_id == 0)
    {
        return 0;
    }

    for (index = 0U; index < BOOK_CATALOG_MAX_ITEMS; index++)
    {
        if (strcmp(s_book_catalog[index].book_id, book_id) == 0)
        {
            return &s_book_catalog[index];
        }
    }

    return 0;
}

uint8_t book_catalog_search(const char *keyword,
                           const book_catalog_item_t **output,
                           uint8_t max_output)
{
    uint8_t index;
    uint8_t result_count = 0U;

    if ((keyword == 0) || (output == 0) || (max_output == 0U))
    {
        return 0U;
    }

    for (index = 0U; index < BOOK_CATALOG_MAX_ITEMS; index++)
    {
        const book_catalog_item_t *item = &s_book_catalog[index];
        uint8_t matched = 0U;

        if ((catalog_contains(item->book_id, keyword) != 0U) ||
            (catalog_contains(item->title, keyword) != 0U) ||
            (catalog_contains(item->pinyin, keyword) != 0U) ||
            (catalog_contains(item->initials, keyword) != 0U) ||
            (catalog_contains(item->author, keyword) != 0U) ||
            (catalog_contains(item->call_no, keyword) != 0U))
        {
            matched = 1U;
        }

        if ((matched != 0U) && (result_count < max_output))
        {
            output[result_count] = item;
            result_count++;
        }
    }

    return result_count;
}
