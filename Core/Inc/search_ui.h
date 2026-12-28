#ifndef __SEARCH_UI_H
#define __SEARCH_UI_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*
 * LCD 本地书目检索界面（FR-E01/E02/E03/E05 的终端侧演示）。
 * 三按键输入模型（板载 WK_UP / KEY1 / KEY0）：
 *   输入页：KEY1 拨动当前位字符，KEY0 确认该位并前进（当前位为 END 即提交检索），
 *           WK_UP 退格；光标在第一位时按 WK_UP 退出检索页。
 *   结果页：KEY1/UP 上下移动，KEY0 进入详情（或 EDIT KEYWORD / EXIT）。
 *   详情页：KEY0 返回结果页，KEY1 切换下一本（循环），WK_UP 打开室内地图导航页。
 *   导航页：KEY0 返回详情，KEY1 切换下一本的导航地图，WK_UP 返回详情。
 *   未找到：显示提示与 3 条相近书目，KEY0 回输入页，WK_UP 退出。
 * 检索历史保留本次上电会话最近 10 条（RAM，掉电清空）。
 * 返回值：1 表示检索界面正在占用屏幕与按键，0 表示已退出、交还主循环。
 */
#define SEARCH_UI_KEY_K0 0U
#define SEARCH_UI_KEY_K1 1U
#define SEARCH_UI_KEY_UP 2U
#define SEARCH_UI_KEY_NONE 0xFFU

uint8_t search_ui_task(uint8_t key_code);

#ifdef __cplusplus
}
#endif

#endif /* __SEARCH_UI_H */