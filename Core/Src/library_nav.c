#include "library_nav.h"
#include <stdio.h>
#include <string.h>
#include "lcd.h"

/*
 * 演示书库室内平面图（30 列 x 11 行）：
 * - S：入口/检索终端位置（第 9 行第 14 列）
 * - A1/A2/A3/A4、B1/B2/B3、C1、D1：书架占据格
 * - '.'：可通行通道
 * 说明：这是课程演示用的静态室内平面图，架位为最近一次上架/归还记录，
 * 不是 UWB/蓝牙信标等实时室内定位。
 */
static const char *const s_base_map[LIB_NAV_ROWS] =
{
    "##############################",
    "#............................#",
    "#..A2.....A3........B2....B3.#",
    "#..A2.....A3........B2....B3.#",
    "#............................#",
    "#..A1.....A4........B1.......#",
    "#..A1.....A4........B1.......#",
    "#............................#",
    "#..D1.................C1.....#",
    "#.............S..............#",
    "##############################"
};

#define NAV_CELLS (LIB_NAV_ROWS * LIB_NAV_COLS)
#define NAV_CELL_INDEX(r, c) ((uint16_t)((r) * LIB_NAV_COLS + (c)))

static uint8_t s_passable[NAV_CELLS];
static uint8_t s_is_target[NAV_CELLS];
static int16_t s_parent[NAV_CELLS];
static uint16_t s_queue[NAV_CELLS];
static uint16_t s_path[NAV_CELLS];

const char *library_nav_dir_text(uint8_t dir)
{
    switch (dir)
    {
    case 0U:
        return "UP";
    case 1U:
        return "DOWN";
    case 2U:
        return "LEFT";
    case 3U:
        return "RIGHT";
    default:
        return "NONE";
    }
}

static uint8_t nav_is_passable_char(char c)
{
    return ((c == '.') || (c == 'S')) ? 1U : 0U;
}

/* 将 "A-3-12" 解析成地图上的书架标签 "A3"。 */
static uint8_t nav_make_shelf_label(const char *shelf_code, char label[3])
{
    if ((shelf_code == 0) || (shelf_code[0] == '\0') ||
        (shelf_code[1] != '-') || (shelf_code[2] == '\0'))
    {
        return 0U;
    }
    label[0] = shelf_code[0];
    label[1] = shelf_code[2];
    label[2] = '\0';
    return 1U;
}

static uint8_t nav_grid_char(uint8_t row, uint8_t col)
{
    return (uint8_t)s_base_map[row][col];
}

uint8_t library_nav_build(const char *shelf_code, library_nav_route_t *route)
{
    char label[3];
    uint8_t r;
    uint8_t c;
    uint16_t start = 0U;
    uint16_t dest = 0xFFFFU;
    uint16_t head = 0U;
    uint16_t tail = 0U;
    uint16_t i;
    uint16_t path_count = 0U;
    uint16_t cursor;
    int16_t dr[4] = { -1, 1, 0, 0 };
    int16_t dc[4] = { 0, 0, -1, 1 };
    uint8_t d;
    char *out;
    uint16_t out_cap;
    uint16_t out_len = 0U;

    if (route == 0)
    {
        return 0U;
    }
    (void)memset(route, 0, sizeof(*route));
    if (nav_make_shelf_label(shelf_code, label) == 0U)
    {
        snprintf(route->steps_text, sizeof(route->steps_text), "INVALID_SHELF");
        return 0U;
    }

    for (i = 0U; i < NAV_CELLS; i++)
    {
        s_passable[i] = 0U;
        s_is_target[i] = 0U;
        s_parent[i] = -1;
    }

    /* 基础可通行格、入口 S、书架相邻目标格。 */
    for (r = 0U; r < LIB_NAV_ROWS; r++)
    {
        for (c = 0U; c < LIB_NAV_COLS; c++)
        {
            uint16_t idx = NAV_CELL_INDEX(r, c);
            char ch = (char)nav_grid_char(r, c);

            if (ch == 'S')
            {
                start = idx;
            }
            if (nav_is_passable_char(ch) != 0U)
            {
                s_passable[idx] = 1U;
            }
        }
    }

    /* 找到标签（例如 A3）的所有占用格，并把其四邻可通行格标为目标。 */
    for (r = 0U; r < LIB_NAV_ROWS; r++)
    {
        for (c = 0U; c + 1U < LIB_NAV_COLS; c++)
        {
            if ((s_base_map[r][c] == label[0]) &&
                (s_base_map[r][c + 1U] == label[1]))
            {
                uint8_t edge_row = r;
                uint8_t edge_col = c;

                for (d = 0U; d < 4U; d++)
                {
                    int16_t nr = (int16_t)edge_row + dr[d];
                    int16_t nc = (int16_t)edge_col + dc[d];
                    uint16_t nidx;

                    if ((nr < 0) || (nr >= (int16_t)LIB_NAV_ROWS) ||
                        (nc < 0) || (nc >= (int16_t)LIB_NAV_COLS))
                    {
                        continue;
                    }
                    nidx = NAV_CELL_INDEX((uint8_t)nr, (uint8_t)nc);
                    if (s_passable[nidx] != 0U)
                    {
                        s_is_target[nidx] = 1U;
                    }
                }

                /* 标签宽 2 格、高 2 格；两个连续格都标目标即可。 */
                edge_col = c + 1U;
                for (d = 0U; d < 4U; d++)
                {
                    int16_t nr = (int16_t)edge_row + dr[d];
                    int16_t nc = (int16_t)edge_col + dc[d];
                    uint16_t nidx;

                    if ((nr < 0) || (nr >= (int16_t)LIB_NAV_ROWS) ||
                        (nc < 0) || (nc >= (int16_t)LIB_NAV_COLS))
                    {
                        continue;
                    }
                    nidx = NAV_CELL_INDEX((uint8_t)nr, (uint8_t)nc);
                    if (s_passable[nidx] != 0U)
                    {
                        s_is_target[nidx] = 1U;
                    }
                }
            }
        }
    }

    /* BFS 从入口 S 找最近的书架相邻通道格。 */
    s_parent[start] = (int16_t)start;
    s_queue[tail++] = start;
    while (head < tail)
    {
        uint16_t cur = s_queue[head++];
        uint8_t cr = (uint8_t)(cur / LIB_NAV_COLS);
        uint8_t cc = (uint8_t)(cur % LIB_NAV_COLS);
        uint8_t reached_target = s_is_target[cur];

        if (reached_target != 0U)
        {
            dest = cur;
            break;
        }

        for (d = 0U; d < 4U; d++)
        {
            int16_t nr = (int16_t)cr + dr[d];
            int16_t nc = (int16_t)cc + dc[d];
            uint16_t nidx;

            if ((nr < 0) || (nr >= (int16_t)LIB_NAV_ROWS) ||
                (nc < 0) || (nc >= (int16_t)LIB_NAV_COLS))
            {
                continue;
            }
            nidx = NAV_CELL_INDEX((uint8_t)nr, (uint8_t)nc);
            if ((s_passable[nidx] != 0U) && (s_parent[nidx] == -1))
            {
                s_parent[nidx] = (int16_t)cur;
                s_queue[tail++] = nidx;
            }
        }
    }

    if (dest == 0xFFFFU)
    {
        snprintf(route->steps_text, sizeof(route->steps_text),
                 "NO_ROUTE_FOR_%s", shelf_code);
        return 0U;
    }

    /* 回溯路径（dest 到 start），再反转成 start 到 dest。 */
    cursor = dest;
    while (1)
    {
        if (path_count >= NAV_CELLS)
        {
            return 0U;
        }
        s_path[path_count++] = cursor;
        if (cursor == start)
        {
            break;
        }
        if (s_parent[cursor] < 0)
        {
            return 0U;
        }
        cursor = (uint16_t)s_parent[cursor];
    }
    for (i = 0U; i < (path_count / 2U); i++)
    {
        uint16_t tmp = s_path[i];
        s_path[i] = s_path[path_count - 1U - i];
        s_path[path_count - 1U - i] = tmp;
    }

    route->valid = 1U;
    route->dest_row = (uint8_t)(dest / LIB_NAV_COLS);
    route->dest_col = (uint8_t)(dest % LIB_NAV_COLS);
    route->distance = (uint16_t)(path_count - 1U);

    /* 复制底图并标记 S、路径星号、D。 */
    for (r = 0U; r < LIB_NAV_ROWS; r++)
    {
        (void)memcpy(route->map[r], s_base_map[r], LIB_NAV_COLS);
        route->map[r][LIB_NAV_COLS] = '\0';
    }

    /* 生成方向分段并压缩连续同方向步数。 */
    route->seg_count = 0U;
    out = route->steps_text;
    out_cap = (uint16_t)sizeof(route->steps_text);
    for (i = 1U; i < path_count; i++)
    {
        uint16_t prev = s_path[i - 1U];
        uint16_t cur = s_path[i];
        uint8_t pr = (uint8_t)(prev / LIB_NAV_COLS);
        uint8_t pc = (uint8_t)(prev % LIB_NAV_COLS);
        uint8_t cr = (uint8_t)(cur / LIB_NAV_COLS);
        uint8_t cc = (uint8_t)(cur % LIB_NAV_COLS);
        uint8_t dir;

        if (cr < pr)
        {
            dir = 0U; /* UP */
        }
        else if (cr > pr)
        {
            dir = 1U; /* DOWN */
        }
        else if (cc < pc)
        {
            dir = 2U; /* LEFT */
        }
        else
        {
            dir = 3U; /* RIGHT */
        }

        if ((route->seg_count > 0U) &&
            (route->seg_dir[route->seg_count - 1U] == dir))
        {
            route->seg_cells[route->seg_count - 1U]++;
        }
        else if (route->seg_count < LIB_NAV_MAX_SEGS)
        {
            route->seg_dir[route->seg_count] = dir;
            route->seg_cells[route->seg_count] = 1U;
            route->seg_count++;
        }
    }

    for (i = 0U; i < route->seg_count; i++)
    {
        int written;
        uint8_t dir = route->seg_dir[i];
        uint16_t cells = route->seg_cells[i];

        if (i > 0U)
        {
            written = snprintf(out + out_len, out_cap - out_len, ", ");
        }
        else
        {
            written = 0;
        }
        if ((written < 0) || ((uint16_t)written >= (out_cap - out_len)))
        {
            break;
        }
        out_len = (uint16_t)(out_len + (uint16_t)written);
        written = snprintf(out + out_len, out_cap - out_len, "%s %u",
                           library_nav_dir_text(dir),
                           (unsigned int)cells);
        if ((written < 0) || ((uint16_t)written >= (out_cap - out_len)))
        {
            break;
        }
        out_len = (uint16_t)(out_len + (uint16_t)written);
    }
    if (out_len == 0U)
    {
        (void)snprintf(route->steps_text, sizeof(route->steps_text), "AT_GOAL");
    }

    /* 路径覆盖到平面图：仅覆盖可通行格，S 与 D 保留。 */
    for (i = 0U; i < path_count; i++)
    {
        uint16_t idx = s_path[i];
        uint8_t pr = (uint8_t)(idx / LIB_NAV_COLS);
        uint8_t pc = (uint8_t)(idx % LIB_NAV_COLS);

        if ((idx != start) && (idx != dest) &&
            (route->map[pr][pc] == '.'))
        {
            route->map[pr][pc] = '*';
        }
    }
    route->map[start / LIB_NAV_COLS][start % LIB_NAV_COLS] = 'S';
    route->map[dest / LIB_NAV_COLS][dest % LIB_NAV_COLS] = 'D';
    return 1U;
}

void library_nav_print_serial(const book_catalog_item_t *item)
{
    static library_nav_route_t route;
    uint8_t index;

    if (item == 0)
    {
        return;
    }
    if (library_nav_build(item->shelf_code, &route) == 0U)
    {
        printf("NAV_ROUTE_FAIL book=%s shelf=%s reason=NO_ROUTE\r\n",
               item->book_id, item->shelf_code);
        return;
    }

    printf("NAV_ROUTE_OK book=%s shelf=%s distance=%u dest_row=%u "
           "dest_col=%u segments=%u steps=%s\r\n",
           item->book_id,
           item->shelf_code,
           (unsigned int)route.distance,
           (unsigned int)route.dest_row,
           (unsigned int)route.dest_col,
           (unsigned int)route.seg_count,
           route.steps_text);

    for (index = 0U; index < route.seg_count; index++)
    {
        printf("NAV_STEP n=%u dir=%s cells=%u\r\n",
               (unsigned int)(index + 1U),
               library_nav_dir_text(route.seg_dir[index]),
               (unsigned int)route.seg_cells[index]);
    }

    printf("NAV_MAP_BEGIN cols=%u rows=%u\r\n",
           (unsigned int)LIB_NAV_COLS,
           (unsigned int)LIB_NAV_ROWS);
    for (index = 0U; index < LIB_NAV_ROWS; index++)
    {
        printf("%s\r\n", route.map[index]);
    }
    printf("NAV_MAP_END\r\n");
}

void library_nav_draw_lcd(const library_nav_route_t *route,
                          const book_catalog_item_t *item,
                          uint8_t hit_index,
                          uint8_t hit_total)
{
    char line[48];
    uint8_t row;

    if ((route == 0) || (item == 0) || (route->valid == 0U))
    {
        lcd_fill(0, 104, 239, 319, WHITE);
        lcd_show_string(16, 108, 224, 16, 16, "NAV ERROR", RED);
        lcd_show_string(16, 130, 224, 16, 16, "NO ROUTE FOR SHELF", BLACK);
        lcd_show_string(16, 294, 224, 16, 16, "K0:BACK", MAGENTA);
        return;
    }

    lcd_fill(0, 104, 239, 319, WHITE);
    (void)snprintf(line, sizeof(line), "NAV %s %u/%u",
                   item->book_id,
                   (unsigned int)(hit_index + 1U),
                   (unsigned int)hit_total);
    lcd_show_string(12, 106, 228, 16, 16, line, RED);
    (void)snprintf(line, sizeof(line), "SHELF:%s DIST:%u",
                   item->shelf_code,
                   (unsigned int)route->distance);
    lcd_show_string(12, 124, 228, 16, 16, line, BLUE);

    /* 30 列 x 11 行小地图：x=4, y=142, 12px 字体（宽 6px），整体 180x132。 */
    for (row = 0U; row < LIB_NAV_ROWS; row++)
    {
        lcd_show_string(4, (uint16_t)(142U + row * 12U), 180, 12, 12,
                        (char *)route->map[row], DARKBLUE);
    }

    (void)snprintf(line, sizeof(line), "%.37s", route->steps_text);
    lcd_show_string(12, 280, 228, 12, 12, line, BLACK);
    lcd_show_string(12, 298, 228, 16, 16, "K0:BACK K1:NEXT UP:DETAIL",
                    MAGENTA);
}