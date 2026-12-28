#ifndef __LIBRARY_NAV_H
#define __LIBRARY_NAV_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"
#include "book_catalog.h"

#define LIB_NAV_COLS 30U
#define LIB_NAV_ROWS 11U
#define LIB_NAV_MAX_SEGS 16U

/* 方向编号：0=UP, 1=DOWN, 2=LEFT, 3=RIGHT */
typedef struct
{
    uint8_t valid;
    uint8_t dest_row;
    uint8_t dest_col;
    uint16_t distance;
    uint8_t seg_count;
    uint8_t seg_dir[LIB_NAV_MAX_SEGS];
    uint16_t seg_cells[LIB_NAV_MAX_SEGS];
    char steps_text[96];
    char map[LIB_NAV_ROWS][LIB_NAV_COLS + 1U];
} library_nav_route_t;

/*
 * 根据书目架位号（形如 A-3-12）在 30x11 室内平面图上做 BFS 最短路。
 * 地图中 S 为入口，字母数字块为书架，'.' 为可通行通道；目标为书架相邻通道格。
 * 返回 1 成功，0 失败（架位无效/无路）。
 */
uint8_t library_nav_build(const char *shelf_code, library_nav_route_t *route);
const char *library_nav_dir_text(uint8_t dir);

/* 串口输出 NAV_ROUTE/NAV_STEP/NAV_MAP，旧 NAV_OK 行由调用方保留。 */
void library_nav_print_serial(const book_catalog_item_t *item);

/* 在 LCD 上绘制导航地图页（y>=104 区域）。 */
void library_nav_draw_lcd(const library_nav_route_t *route,
                          const book_catalog_item_t *item,
                          uint8_t hit_index,
                          uint8_t hit_total);

#ifdef __cplusplus
}
#endif

#endif /* __LIBRARY_NAV_H */