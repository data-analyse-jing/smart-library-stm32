#include "search_ui.h"
#include <stdio.h>
#include <string.h>
#include "lcd.h"
#include "book_catalog.h"
#include "loan_service.h"
#include "library_nav.h"
#include "sdcard.h"

#define SEARCH_PAGE_INPUT 0U
#define SEARCH_PAGE_RESULT 1U
#define SEARCH_PAGE_DETAIL 2U
#define SEARCH_PAGE_NOTFOUND 3U
#define SEARCH_PAGE_NAV 4U

#define SEARCH_KEYWORD_MAX 8U
#define SEARCH_HISTORY_MAX 10U
#define SEARCH_PAGE_ROWS 8U
#define SEARCH_SUGGEST_MAX 3U

/*
 * 虚拟字符轮：索引 0 是空格，用作“结束符”（输入页显示为 _）；
 * 之后依次是 A-Z、0-9、'.'、'/'、'-'，覆盖首字母、全拼、作者、索书号入口。
 */
static const char s_charset[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789./-";
#define SEARCH_CHARSET_LEN (uint8_t)(sizeof(s_charset) - 1U)

static uint8_t s_active = 0U;
static uint8_t s_page = SEARCH_PAGE_INPUT;
static uint8_t s_slots[SEARCH_KEYWORD_MAX]; /* 每个位置当前字符在 s_charset 中的下标 */
static uint8_t s_pos = 0U;                  /* 当前编辑位置；[0, s_pos) 已确认 */
static char s_keyword[SEARCH_KEYWORD_MAX + 1U];
static const book_catalog_item_t *s_matches[BOOK_CATALOG_MAX_ITEMS];
static uint8_t s_match_count = 0U;
static uint8_t s_cursor = 0U;      /* 结果页行游标：0..match_count-1=条目，其后 EDIT/EXIT */
static uint8_t s_detail_index = 0U; /* 详情页当前书目在 s_matches 中的下标 */
static const book_catalog_item_t *s_suggest[SEARCH_SUGGEST_MAX];
static uint8_t s_suggest_count = 0U;
static library_nav_route_t s_nav_route;
static uint8_t s_nav_index = 0U;

/* 会话内检索历史（仅 RAM，掉电即空，符合 FR-E03 不写存储、不关联读者）。 */
static char s_history[SEARCH_HISTORY_MAX][SEARCH_KEYWORD_MAX + 1U];
static uint8_t s_history_count = 0U;
static uint8_t s_history_next = 0U;

static char search_upper(char c)
{
    if ((c >= 'a') && (c <= 'z'))
    {
        return (char)(c - ('a' - 'A'));
    }
    return c;
}

static const char *search_state_text(uint8_t state)
{
    switch (state)
    {
    case LOAN_BOOK_STATE_AVAILABLE:
        return "AVAILABLE";
    case LOAN_BOOK_STATE_BORROWED:
        return "BORROWED";
    case LOAN_BOOK_STATE_HELD:
        return "HELD";
    case LOAN_BOOK_STATE_LOST:
        return "LOST";
    case LOAN_BOOK_STATE_DAMAGED:
        return "DAMAGED";
    case LOAN_BOOK_STATE_WITHDRAWN:
        return "WITHDRAWN";
    default:
        return "UNKNOWN";
    }
}

static const char *search_item_state(const book_catalog_item_t *item, uint8_t *state_out)
{
    uint8_t state = 0U;

    if (loan_service_get_book_state_by_id(item->book_id, &state) == 0U)
    {
        state = 0U;
    }
    if (state_out != 0)
    {
        *state_out = state;
    }
    return search_state_text(state);
}

/* 返回小写关键字在 text 中首次出现位置（大小写不敏感），-1 表示未命中。 */
static int16_t search_find_ci(const char *text, const char *keyword)
{
    uint16_t text_len = (uint16_t)strlen(text);
    uint16_t key_len = (uint16_t)strlen(keyword);
    uint16_t start;
    uint16_t offset;

    if ((key_len == 0U) || (key_len > text_len))
    {
        return -1;
    }

    for (start = 0U; (uint16_t)(start + key_len) <= text_len; start++)
    {
        for (offset = 0U; offset < key_len; offset++)
        {
            if (search_upper(text[start + offset]) != search_upper(keyword[offset]))
            {
                break;
            }
        }
        if (offset == key_len)
        {
            return (int16_t)start;
        }
    }
    return -1;
}

/* 固定 8 像素字宽分段绘制，把命中的关键字子串用高亮色显示（FR-E05）。 */
static void search_draw_hl(uint16_t x, uint16_t y, const char *text,
                           const char *keyword, uint16_t base_color,
                           uint16_t hl_color)
{
    char buffer[40];
    uint16_t text_len = (uint16_t)strlen(text);
    uint16_t key_len = (uint16_t)strlen(keyword);
    int16_t hit = search_find_ci(text, keyword);
    uint16_t prefix_len = 0U;
    uint16_t suffix_len = 0U;

    if (hit < 0)
    {
        lcd_show_string(x, y, (uint16_t)(text_len * 8U), 16, 16, (char *)text, base_color);
        return;
    }

    prefix_len = (uint16_t)hit;
    if ((uint16_t)(prefix_len + key_len) < text_len)
    {
        suffix_len = (uint16_t)(text_len - prefix_len - key_len);
    }

    if (prefix_len > 0U)
    {
        (void)memcpy(buffer, text, prefix_len);
        buffer[prefix_len] = '\0';
        lcd_show_string(x, y, (uint16_t)(prefix_len * 8U), 16, 16, buffer, base_color);
    }
    (void)memcpy(buffer, text + prefix_len, key_len);
    buffer[key_len] = '\0';
    lcd_show_string((uint16_t)(x + prefix_len * 8U), y, (uint16_t)(key_len * 8U), 16, 16,
                    buffer, hl_color);
    if (suffix_len > 0U)
    {
        (void)memcpy(buffer, text + prefix_len + key_len, suffix_len);
        buffer[suffix_len] = '\0';
        lcd_show_string((uint16_t)(x + (prefix_len + key_len) * 8U), y,
                        (uint16_t)(suffix_len * 8U), 16, 16, buffer, base_color);
    }
}

static void search_rebuild_keyword(void)
{
    uint8_t index;
    uint8_t length = 0U;

    for (index = 0U; (index < s_pos) && (index < SEARCH_KEYWORD_MAX); index++)
    {
        char value = s_charset[s_slots[index]];

        if (value == ' ')
        {
            break;
        }
        s_keyword[length] = value;
        length++;
    }
    s_keyword[length] = '\0';
}

static uint8_t search_score_char(const char *text, char wanted)
{
    while (*text != '\0')
    {
        if (search_upper(*text) == wanted)
        {
            return 1U;
        }
        text++;
    }
    return 0U;
}

/* 无结果时挑 3 条“相近书名”：按关键字字符在首字母/书号/索书号/全拼中的命中数打分。 */
static void search_build_suggestions(void)
{
    uint8_t item_count = book_catalog_count();
    uint8_t scores[BOOK_CATALOG_MAX_ITEMS];
    uint8_t chosen[BOOK_CATALOG_MAX_ITEMS];
    uint8_t index;
    uint8_t pick;
    uint8_t best;
    uint8_t best_score;
    const char *cursor;

    for (index = 0U; index < BOOK_CATALOG_MAX_ITEMS; index++)
    {
        scores[index] = 0U;
        chosen[index] = 0U;
        if (index < item_count)
        {
            const book_catalog_item_t *item = book_catalog_get(index);

            for (cursor = s_keyword; *cursor != '\0'; cursor++)
            {
                char wanted = search_upper(*cursor);

                if ((search_score_char(item->initials, wanted) != 0U) ||
                    (search_score_char(item->book_id, wanted) != 0U) ||
                    (search_score_char(item->call_no, wanted) != 0U))
                {
                    scores[index]++;
                }
                if (search_score_char(item->pinyin, wanted) != 0U)
                {
                    scores[index]++;
                }
            }
        }
    }

    s_suggest_count = 0U;
    for (pick = 0U; pick < SEARCH_SUGGEST_MAX; pick++)
    {
        best = 0xFFU;
        best_score = 0U;
        for (index = 0U; index < item_count; index++)
        {
            if ((chosen[index] == 0U) && (scores[index] > best_score))
            {
                best_score = scores[index];
                best = index;
            }
        }
        if (best == 0xFFU)
        {
            /* 分数不足 3 条时按书目顺序补齐，保证始终给满 3 条相近书名。 */
            for (index = 0U; index < item_count; index++)
            {
                if (chosen[index] == 0U)
                {
                    best = index;
                    break;
                }
            }
            if (best == 0xFFU)
            {
                break;
            }
        }
        chosen[best] = 1U;
        s_suggest[s_suggest_count] = book_catalog_get(best);
        s_suggest_count++;
    }
}

static void search_run(void)
{
    s_match_count = book_catalog_search(s_keyword, s_matches, BOOK_CATALOG_MAX_ITEMS);
    if (s_match_count == 0U)
    {
        search_build_suggestions();
    }
}

static void search_history_push(const char *keyword)
{
    uint8_t index;

    if (keyword[0] == '\0')
    {
        return;
    }
    for (index = 0U; index < s_history_count; index++)
    {
        if (strcmp(s_history[index], keyword) == 0)
        {
            return; /* 已检索过，不重复占历史名额 */
        }
    }
    (void)strncpy(s_history[s_history_next], keyword, SEARCH_KEYWORD_MAX);
    s_history[s_history_next][SEARCH_KEYWORD_MAX] = '\0';
    s_history_next = (uint8_t)((s_history_next + 1U) % SEARCH_HISTORY_MAX);
    if (s_history_count < SEARCH_HISTORY_MAX)
    {
        s_history_count++;
    }
}

static void search_build_word_line(char *out, uint16_t capacity)
{
    uint8_t index;
    uint8_t n = 0U;

    n = (uint8_t)snprintf(out, capacity, "WORD: ");
    for (index = 0U; (index < s_pos) && (index < SEARCH_KEYWORD_MAX); index++)
    {
        out[n++] = s_charset[s_slots[index]];
    }
    if (s_pos < SEARCH_KEYWORD_MAX)
    {
        char value = s_charset[s_slots[s_pos]];

        out[n++] = '[';
        out[n++] = (value == ' ') ? '_' : value;
        out[n++] = ']';
    }
    else
    {
        out[n++] = '[';
        out[n++] = 'E';
        out[n++] = 'N';
        out[n++] = 'D';
        out[n++] = ']';
    }
    out[n] = '\0';
}

static void search_render_input(void)
{
    char line[48];
    char word_line[24];
    uint8_t index;

    lcd_fill(0, 104, 239, 319, WHITE);
    lcd_show_string(16, 108, 224, 16, 16, "BOOK SEARCH - KEYWORD", RED);

    search_build_word_line(word_line, sizeof(word_line));
    lcd_show_string(16, 128, 224, 16, 16, word_line, BLACK);

    (void)snprintf(line, sizeof(line), "HITS:%u KEYLEN:%u",
                   (unsigned int)s_match_count,
                   (unsigned int)strlen(s_keyword));
    lcd_show_string(16, 148, 224, 16, 16, line, DARKBLUE);

    for (index = 0U; (index < s_match_count) && (index < 3U); index++)
    {
        (void)snprintf(line, sizeof(line), " %s %s",
                       s_matches[index]->book_id, s_matches[index]->initials);
        lcd_show_string(16, (uint16_t)(168U + index * 20U), 224, 16, 16, line, BLACK);
    }
    if ((s_match_count == 0U) && (s_keyword[0] != '\0'))
    {
        lcd_show_string(16, 168, 224, 16, 16, " NO MATCH - K0 SEES TIPS", RED);
    }

    (void)snprintf(line, sizeof(line), "HISTORY N=%u (THIS SESSION ONLY)",
                   (unsigned int)s_history_count);
    lcd_show_string(16, 232, 230, 16, 16, line, DARKBLUE);

    line[0] = '\0';
    {
        uint8_t n = (uint8_t)snprintf(line, sizeof(line), "HIST:");
        for (index = 0U; (index < 3U) && (index < s_history_count); index++)
        {
            uint8_t slot = (uint8_t)((s_history_next + SEARCH_HISTORY_MAX - 1U - index) %
                                     SEARCH_HISTORY_MAX);
            n = (uint8_t)(n + snprintf(&line[n], (uint16_t)(sizeof(line) - n), " %u)%s",
                                       (unsigned int)(index + 1U), s_history[slot]));
        }
    }
    lcd_show_string(16, 252, 230, 16, 16, line, BLACK);
    lcd_show_string(16, 274, 224, 16, 16, "K1:CHAR K0:NEXT", MAGENTA);
    lcd_show_string(16, 294, 224, 16, 16, "UP:DEL(AT 1ST=EXIT)", MAGENTA);
}

static void search_render_result(void)
{
    char line[48];
    uint8_t row_count = (uint8_t)(s_match_count + 2U);
    uint8_t page_count = (uint8_t)((row_count + SEARCH_PAGE_ROWS - 1U) / SEARCH_PAGE_ROWS);
    uint8_t page = (uint8_t)(s_cursor / SEARCH_PAGE_ROWS);
    uint8_t first = (uint8_t)(page * SEARCH_PAGE_ROWS);
    uint8_t visible;
    uint8_t row_index;

    lcd_fill(0, 104, 239, 319, WHITE);
    (void)snprintf(line, sizeof(line), "RES:%u P%u/%u KW:%s",
                   (unsigned int)s_match_count,
                   (unsigned int)(page + 1U),
                   (unsigned int)page_count,
                   s_keyword);
    lcd_show_string(16, 108, 230, 16, 16, line, RED);
    lcd_show_string(16, 126, 230, 16, 16, "HIT HIGHLIGHTED IN RED/BLUE", DARKBLUE);

    for (visible = 0U; visible < SEARCH_PAGE_ROWS; visible++)
    {
        uint16_t y = (uint16_t)(146U + visible * 18U);
        uint16_t base_color;
        uint16_t hl_color;

        row_index = (uint8_t)(first + visible);
        if (row_index >= row_count)
        {
            break;
        }
        base_color = (row_index == s_cursor) ? RED : BLACK;
        hl_color = (row_index == s_cursor) ? BLUE : RED;

        if (row_index < s_match_count)
        {
            const book_catalog_item_t *item = s_matches[row_index];

            lcd_show_string(16, y, 8, 16, 16, (row_index == s_cursor) ? ">" : " ", base_color);
            search_draw_hl(26, y, item->book_id, s_keyword, base_color, hl_color);
            search_draw_hl(94, y, item->initials, s_keyword, base_color, hl_color);
        }
        else if (row_index == s_match_count)
        {
            lcd_show_string(16, y, 224, 16, 16,
                            (row_index == s_cursor) ? "> [EDIT KEYWORD]" : "  [EDIT KEYWORD]",
                            base_color);
        }
        else
        {
            lcd_show_string(16, y, 224, 16, 16,
                            (row_index == s_cursor) ? "> [EXIT SEARCH]" : "  [EXIT SEARCH]",
                            base_color);
        }
    }

    lcd_show_string(16, 296, 224, 16, 16, "K1:DOWN UP:UP K0:OK", MAGENTA);
}

static void search_render_notfound(void)
{
    char line[48];
    uint8_t index;

    lcd_fill(0, 104, 239, 319, WHITE);
    lcd_show_string(16, 108, 230, 16, 16, "NOT FOUND", RED);
    (void)snprintf(line, sizeof(line), "KW: %s", s_keyword);
    lcd_show_string(16, 128, 230, 16, 16, line, BLACK);
    lcd_show_string(16, 150, 224, 16, 16, "CHECK TITLE OR ASK LIBRARIAN", DARKBLUE);
    lcd_show_string(16, 180, 224, 16, 16, "SIMILAR TITLES:", DARKBLUE);

    for (index = 0U; index < s_suggest_count; index++)
    {
        uint8_t state_out = 0U;

        (void)snprintf(line, sizeof(line), " %u) %s %s %s",
                       (unsigned int)(index + 1U),
                       s_suggest[index]->book_id,
                       s_suggest[index]->initials,
                       search_item_state(s_suggest[index], &state_out));
        lcd_show_string(16, (uint16_t)(200U + index * 22U), 230, 16, 16, line, BLACK);
    }

    lcd_show_string(16, 294, 224, 16, 16, "K0:EDIT WORD UP:EXIT", MAGENTA);
}

static void search_log_detail(const book_catalog_item_t *item)
{
    uint8_t state_out = 0U;
    const char *state_text = search_item_state(item, &state_out);

    printf("SEARCH_UI_DETAIL book=%s initials=%s call=%s shelf=%s state=%s\r\n",
           item->book_id, item->initials, item->call_no, item->shelf_code, state_text);
}

static void search_log_nav(const book_catalog_item_t *item)
{
    char log_line[128];

    if (s_nav_route.valid != 0U)
    {
        printf("SEARCH_UI_NAV book=%s shelf=%s distance=%u steps=%s\r\n",
               item->book_id, item->shelf_code,
               (unsigned int)s_nav_route.distance, s_nav_route.steps_text);
        (void)snprintf(log_line, sizeof(log_line),
                       "NAV,%s,%s,dist=%u,steps=%.47s",
                       item->book_id, item->shelf_code,
                       (unsigned int)s_nav_route.distance,
                       s_nav_route.steps_text);
    }
    else
    {
        printf("SEARCH_UI_NAV book=%s shelf=%s distance=0 steps=NO_ROUTE\r\n",
               item->book_id, item->shelf_code);
        (void)snprintf(log_line, sizeof(log_line),
                       "NAV,%s,%s,dist=0,steps=NO_ROUTE",
                       item->book_id, item->shelf_code);
    }
    (void)sdcard_append_line("NAVLOG.TXT", log_line);
}

static void search_open_nav(const book_catalog_item_t *item)
{
    (void)library_nav_build(item->shelf_code, &s_nav_route);
    s_nav_index = s_detail_index;
    s_page = SEARCH_PAGE_NAV;
    search_log_nav(item);
    library_nav_draw_lcd(&s_nav_route, item, s_nav_index, s_match_count);
}

static void search_render_detail(void)
{
    char line[48];
    const book_catalog_item_t *item;
    uint8_t state_out = 0U;
    const char *state_text;

    if (s_detail_index >= s_match_count)
    {
        s_detail_index = 0U;
    }
    item = s_matches[s_detail_index];
    state_text = search_item_state(item, &state_out);

    lcd_fill(0, 104, 239, 319, WHITE);
    lcd_show_string(16, 106, 224, 16, 16, "BOOK DETAIL", RED);
    (void)snprintf(line, sizeof(line), "ID: %s", item->book_id);
    lcd_show_string(16, 128, 224, 16, 16, line, BLACK);
    (void)snprintf(line, sizeof(line), "INIT: %s", item->initials);
    lcd_show_string(16, 148, 230, 16, 16, line, BLACK);
    (void)snprintf(line, sizeof(line), "AUTHOR: %s", item->author);
    lcd_show_string(16, 168, 230, 16, 16, line, BLACK);
    (void)snprintf(line, sizeof(line), "CALL: %s", item->call_no);
    lcd_show_string(16, 188, 230, 16, 16, line, BLACK);
    (void)snprintf(line, sizeof(line), "SHELF: %s", item->shelf_code);
    lcd_show_string(16, 208, 224, 16, 16, line, BLUE);
    (void)snprintf(line, sizeof(line), "STATE: %s", state_text);
    lcd_show_string(16, 228, 224, 16, 16, line, GREEN);
    (void)snprintf(line, sizeof(line), "HIT %u OF %u  (SHELF MAY LAG)",
                   (unsigned int)(s_detail_index + 1U),
                   (unsigned int)s_match_count);
    lcd_show_string(16, 254, 230, 16, 16, line, DARKBLUE);
    lcd_show_string(16, 294, 224, 16, 16, "K0:BACK K1:NEXT UP:NAV", MAGENTA);
}

static void search_submit(void)
{
    uint8_t index;

    search_run();
    search_history_push(s_keyword);
    printf("SEARCH_UI_SUBMIT keyword=%s hits=%u history=%u\r\n",
           s_keyword, (unsigned int)s_match_count, (unsigned int)s_history_count);

    if (s_match_count == 0U)
    {
        printf("SEARCH_UI_NOT_FOUND keyword=%s suggest=%s,%s,%s\r\n",
               s_keyword,
               s_suggest[0]->book_id,
               s_suggest[1]->book_id,
               s_suggest[2]->book_id);
        s_page = SEARCH_PAGE_NOTFOUND;
        search_render_notfound();
        return;
    }

    for (index = 0U; index < s_match_count; index++)
    {
        uint8_t state_out = 0U;
        const char *state_text = search_item_state(s_matches[index], &state_out);

        printf("SEARCH_UI_HIT book=%s initials=%s call=%s shelf=%s state=%s\r\n",
               s_matches[index]->book_id, s_matches[index]->initials,
               s_matches[index]->call_no, s_matches[index]->shelf_code, state_text);
    }
    s_cursor = 0U;
    s_page = SEARCH_PAGE_RESULT;
    search_render_result();
}

static void search_edit_keyword(void)
{
    uint8_t length = (uint8_t)strlen(s_keyword);

    if (length >= SEARCH_KEYWORD_MAX)
    {
        s_pos = (uint8_t)(SEARCH_KEYWORD_MAX - 1U);
    }
    else
    {
        s_pos = length;
    }
    s_slots[s_pos] = 0U;
    s_page = SEARCH_PAGE_INPUT;
    search_render_input();
}

static uint8_t search_leave(void)
{
    s_active = 0U;
    printf("SEARCH_UI_EXIT history=%u\r\n", (unsigned int)s_history_count);
    return 0U;
}

uint8_t search_ui_task(uint8_t key_code)
{
    uint8_t row_count;

    if (s_active == 0U)
    {
        if (key_code != SEARCH_UI_KEY_K1)
        {
            return 0U;
        }
        s_active = 1U;
        s_page = SEARCH_PAGE_INPUT;
        (void)memset(s_slots, 0, sizeof(s_slots));
        s_pos = 0U;
        s_keyword[0] = '\0';
        s_cursor = 0U;
        s_detail_index = 0U;
        search_run();
        search_render_input();
        printf("SEARCH_UI_OPEN\r\n");
        return 1U;
    }

    if (key_code == SEARCH_UI_KEY_NONE)
    {
        return 1U;
    }

    if (s_page == SEARCH_PAGE_INPUT)
    {
        if (key_code == SEARCH_UI_KEY_K1)
        {
            if (s_pos < SEARCH_KEYWORD_MAX)
            {
                s_slots[s_pos] = (uint8_t)((s_slots[s_pos] + 1U) % SEARCH_CHARSET_LEN);
                search_rebuild_keyword();
                search_run();
                search_render_input();
            }
        }
        else if (key_code == SEARCH_UI_KEY_K0)
        {
            if (s_pos >= SEARCH_KEYWORD_MAX)
            {
                search_submit();
            }
            else if (s_charset[s_slots[s_pos]] == ' ')
            {
                search_submit(); /* 当前位停在 _（结束符）→ 提交检索 */
            }
            else
            {
                s_pos++;
                if (s_pos < SEARCH_KEYWORD_MAX)
                {
                    s_slots[s_pos] = 0U;
                }
                search_rebuild_keyword();
                search_run();
                if (s_pos >= SEARCH_KEYWORD_MAX)
                {
                    search_submit();
                }
                else
                {
                    search_render_input();
                }
            }
        }
        else if (key_code == SEARCH_UI_KEY_UP)
        {
            if (s_pos > 0U)
            {
                s_pos--;
                s_slots[s_pos] = 0U;
                search_rebuild_keyword();
                search_run();
                search_render_input();
            }
            else
            {
                return search_leave();
            }
        }
        return 1U;
    }

    if (s_page == SEARCH_PAGE_RESULT)
    {
        row_count = (uint8_t)(s_match_count + 2U);
        if (key_code == SEARCH_UI_KEY_K1)
        {
            s_cursor = (uint8_t)((s_cursor + 1U) % row_count);
            search_render_result();
        }
        else if (key_code == SEARCH_UI_KEY_UP)
        {
            s_cursor = (s_cursor == 0U) ? (uint8_t)(row_count - 1U)
                                        : (uint8_t)(s_cursor - 1U);
            search_render_result();
        }
        else if (key_code == SEARCH_UI_KEY_K0)
        {
            if (s_cursor < s_match_count)
            {
                s_detail_index = s_cursor;
                s_page = SEARCH_PAGE_DETAIL;
                search_log_detail(s_matches[s_detail_index]);
                search_render_detail();
            }
            else if (s_cursor == s_match_count)
            {
                search_edit_keyword();
            }
            else
            {
                return search_leave();
            }
        }
        return 1U;
    }

    if (s_page == SEARCH_PAGE_DETAIL)
    {
        if (key_code == SEARCH_UI_KEY_K0)
        {
            s_page = SEARCH_PAGE_RESULT;
            s_cursor = s_detail_index;
            search_render_result();
        }
        else if (key_code == SEARCH_UI_KEY_K1)
        {
            s_detail_index = (uint8_t)((s_detail_index + 1U) % s_match_count);
            search_log_detail(s_matches[s_detail_index]);
            search_render_detail();
        }
        else if (key_code == SEARCH_UI_KEY_UP)
        {
            search_open_nav(s_matches[s_detail_index]);
        }
        return 1U;
    }

    if (s_page == SEARCH_PAGE_NAV)
    {
        if (key_code == SEARCH_UI_KEY_K0)
        {
            s_detail_index = s_nav_index;
            s_page = SEARCH_PAGE_DETAIL;
            search_render_detail();
        }
        else if (key_code == SEARCH_UI_KEY_K1)
        {
            s_nav_index = (uint8_t)((s_nav_index + 1U) % s_match_count);
            (void)library_nav_build(s_matches[s_nav_index]->shelf_code,
                                    &s_nav_route);
            search_log_nav(s_matches[s_nav_index]);
            library_nav_draw_lcd(&s_nav_route, s_matches[s_nav_index],
                                 s_nav_index, s_match_count);
        }
        else if (key_code == SEARCH_UI_KEY_UP)
        {
            s_detail_index = s_nav_index;
            s_page = SEARCH_PAGE_DETAIL;
            search_render_detail();
        }
        return 1U;
    }

    /* SEARCH_PAGE_NOTFOUND */
    if (key_code == SEARCH_UI_KEY_K0)
    {
        search_edit_keyword();
    }
    else if (key_code == SEARCH_UI_KEY_UP)
    {
        return search_leave();
    }
    return 1U;
}