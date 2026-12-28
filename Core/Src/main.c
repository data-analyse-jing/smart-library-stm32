/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : Main program body
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2026 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "lcd.h"
#include "rc522.h"
#include "reader_auth.h"
#include "loan_service.h"
#include "loan_storage.h"
#include "book_catalog.h"
#include "esp_at.h"
#include "mqtt_pack.h"
#include "mqtt_app.h"
#include "hmac_crypto.h"
#include "aes_crypto.h"
#include "beep.h"
#include "rtc_clock.h"
#include "search_ui.h"
#include "sdcard.h"
#include "library_nav.h"
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */
/*
 * 预约模块板载自测开关。
 * 开启后提供 RESERVE_SELFTEST 串口命令：只在 RAM 中构造表满、FIFO 删除、
 * HELD 取消晋升和超时晋升用例，结束后恢复进入命令前的业务表，不写 Flash。
 */
#ifndef LOAN_ENABLE_RESERVE_SELFTEST
#define LOAN_ENABLE_RESERVE_SELFTEST 0
#endif
/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/
UART_HandleTypeDef huart1;

/* USER CODE BEGIN PV */
/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
static void MX_GPIO_Init(void);
static void MX_USART1_UART_Init(void);
/* USER CODE BEGIN PFP */
#define BOARD_KEY_CODE_NONE 0xFFU
#define BOARD_KEY_CODE_UP 2U
#define BOARD_KEY_CODE_KEY1 1U
#define BOARD_KEY_CODE_KEY0 0U

static void board_keys_init(void);
static uint8_t board_key_scan(uint32_t now_ms);
static const char *board_key_name(uint8_t key_code);
static uint8_t admin_ui_task(uint8_t key_code,
                             uint32_t now_ms,
                             uint32_t now_epoch);
static void admin_ui_restore_home(void);
static const char *book_state_text(uint8_t state);
/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */

#define UART_RX_RING_SIZE 128U

/*
 * USART1 接收环形缓冲：
 * - 中断只写 head 和缓冲区，主循环只写 tail；
 * - head/tail 均为 volatile，16 位对齐访问在 Cortex-M3 上可原子执行；
 * - 缓冲区数据先写入，再更新 head，保证主循环看到新 head 时数据已落位。
 */
static volatile uint8_t s_uart_rx_buffer[UART_RX_RING_SIZE];
static volatile uint16_t s_uart_rx_head = 0U;
static volatile uint16_t s_uart_rx_tail = 0U;
static volatile uint32_t s_uart_rx_drop_count = 0U;
static volatile uint32_t s_uart_ore_count = 0U;

static void uart_rx_ring_init(void)
{
    s_uart_rx_head = 0U;
    s_uart_rx_tail = 0U;
    s_uart_rx_drop_count = 0U;
    s_uart_ore_count = 0U;

    HAL_NVIC_SetPriority(USART1_IRQn, 1U, 0U);
    HAL_NVIC_EnableIRQ(USART1_IRQn);
    USART1->CR1 |= USART_CR1_RXNEIE;
}

static uint8_t uart_rx_pop(uint8_t *value)
{
    uint16_t head;
    uint16_t tail;

    if (value == 0)
    {
        return 0U;
    }

    head = s_uart_rx_head;
    tail = s_uart_rx_tail;
    if (head == tail)
    {
        return 0U;
    }

    *value = s_uart_rx_buffer[tail];
    __DMB();
    s_uart_rx_tail = (uint16_t)((tail + 1U) % UART_RX_RING_SIZE);
    return 1U;
}

void USART1_IRQHandler(void)
{
    uint32_t status = USART1->SR;

    /*
     * STM32F1 清除 RXNE/ORE 的顺序是“先读 SR，再读 DR”。
     * ORE 时 DR 中最后一个有效字节仍可取出；环形队列满则丢弃新字节并计数，
     * 不在中断中执行 printf、Flash 或预约业务。
     */
    if ((status & (USART_SR_RXNE | USART_SR_ORE)) != 0U)
    {
        uint8_t data = (uint8_t)(USART1->DR & 0xFFU);

        if ((status & USART_SR_ORE) != 0U)
        {
            s_uart_ore_count++;
        }

        if ((status & USART_SR_RXNE) != 0U)
        {
            uint16_t next_head =
                (uint16_t)((s_uart_rx_head + 1U) % UART_RX_RING_SIZE);

            if (next_head != s_uart_rx_tail)
            {
                s_uart_rx_buffer[s_uart_rx_head] = data;
                __DMB();
                s_uart_rx_head = next_head;
            }
            else
            {
                s_uart_rx_drop_count++;
            }
        }
    }
}

static char s_debt_clear_request[LOAN_READER_ID_LEN] = {0};
static uint8_t s_debt_clear_pending = 0U;
static char s_reserve_cancel_reader[LOAN_READER_ID_LEN] = {0};
static char s_reserve_cancel_book[LOAN_BOOK_ID_LEN] = {0};
static uint8_t s_reserve_cancel_pending = 0U;
static uint8_t s_reserve_list_pending = 0U;
static char s_book_admin_id[LOAN_BOOK_ID_LEN] = {0};
static uint8_t s_book_admin_event = 0U;
static uint8_t s_book_admin_pending = 0U;
static uint8_t s_book_list_pending = 0U;
static uint8_t s_lost_suspect_pending = 0U;
static char s_followup_book_id[LOAN_BOOK_ID_LEN] = {0};
static uint8_t s_followup_action = 0U;
static uint16_t s_followup_days = 0U;
static uint8_t s_followup_pending = 0U;
static uint8_t s_audit_list_pending = 0U;

static uint8_t serial_take_debt_clear_request(char *reader_id,
                                             uint32_t capacity)
{
    if ((s_debt_clear_pending == 0U) || (reader_id == 0) || (capacity == 0U))
    {
        return 0U;
    }

    (void)strncpy(reader_id, s_debt_clear_request, capacity - 1U);
    reader_id[capacity - 1U] = '\0';
    s_debt_clear_request[0] = '\0';
    s_debt_clear_pending = 0U;
    return 1U;
}

static uint8_t serial_take_reserve_cancel_request(char *reader_id,
                                                 uint32_t reader_capacity,
                                                 char *book_id,
                                                 uint32_t book_capacity)
{
    if ((s_reserve_cancel_pending == 0U) || (reader_id == 0) ||
        (book_id == 0) || (reader_capacity == 0U) || (book_capacity == 0U))
    {
        return 0U;
    }

    (void)strncpy(reader_id, s_reserve_cancel_reader, reader_capacity - 1U);
    reader_id[reader_capacity - 1U] = '\0';
    (void)strncpy(book_id, s_reserve_cancel_book, book_capacity - 1U);
    book_id[book_capacity - 1U] = '\0';

    s_reserve_cancel_reader[0] = '\0';
    s_reserve_cancel_book[0] = '\0';
    s_reserve_cancel_pending = 0U;
    return 1U;
}

static uint8_t serial_take_reserve_list_request(void)
{
    uint8_t pending = s_reserve_list_pending;
    s_reserve_list_pending = 0U;
    return pending;
}

static uint8_t serial_take_book_admin_request(char *book_id,
                                              uint32_t capacity,
                                              uint8_t *event)
{
    if ((s_book_admin_pending == 0U) || (book_id == 0) || (event == 0) ||
        (capacity == 0U))
    {
        return 0U;
    }

    (void)strncpy(book_id, s_book_admin_id, capacity - 1U);
    book_id[capacity - 1U] = '\0';
    *event = s_book_admin_event;
    s_book_admin_id[0] = '\0';
    s_book_admin_event = 0U;
    s_book_admin_pending = 0U;
    return 1U;
}

static uint8_t serial_take_book_list_request(void)
{
    uint8_t pending = s_book_list_pending;
    s_book_list_pending = 0U;
    return pending;
}

static uint8_t serial_take_lost_suspect_request(void)
{
    uint8_t pending = s_lost_suspect_pending;
    s_lost_suspect_pending = 0U;
    return pending;
}

static uint8_t serial_take_followup_request(char *book_id,
                                           uint32_t capacity,
                                           uint8_t *action,
                                           uint16_t *promise_days)
{
    if ((s_followup_pending == 0U) || (book_id == 0) || (action == 0) ||
        (promise_days == 0) || (capacity == 0U))
    {
        return 0U;
    }

    (void)strncpy(book_id, s_followup_book_id, capacity - 1U);
    book_id[capacity - 1U] = '\0';
    *action = s_followup_action;
    *promise_days = s_followup_days;

    s_followup_book_id[0] = '\0';
    s_followup_action = 0U;
    s_followup_days = 0U;
    s_followup_pending = 0U;
    return 1U;
}

static uint8_t serial_take_audit_list_request(void)
{
    uint8_t pending = s_audit_list_pending;
    s_audit_list_pending = 0U;
    return pending;
}

#if (LOAN_ENABLE_RESERVE_SELFTEST != 0)
/*
 * 预约算法板载自测。
 * 该函数直接调用正式 loan_service API，不复制一份“测试专用算法”；
 * 所有构造数据只存在于 RAM，结束后恢复命令执行前导出的三张业务表。
 */
static uint8_t reserve_selftest_run(void)
{
    static loan_persist_record_t backup_loans[LOAN_MAX_RECORDS];
    static loan_debt_record_t backup_debts[LOAN_DEBT_MAX_READERS];
    static loan_reserve_record_t backup_reserves[LOAN_RESERVE_MAX_ENTRIES];
    static loan_reserve_record_t work_reserves[LOAN_RESERVE_MAX_ENTRIES];
    static const uint8_t book_uid[LOAN_UID_LEN] =
        {0xFEU, 0x45U, 0x1EU, 0x33U};
    static const uint8_t remove_order[LOAN_RESERVE_MAX_ENTRIES] =
        {0U, 9U, 1U, 8U, 2U, 7U, 3U, 6U, 4U, 5U};
    static const char *held_chain_after_middle_delete[8U] =
        {"RT02", "RT03", "RT04", "RT06", "RT07", "RT08", "RT09", "RT10"};

    uint8_t backup_loan_count;
    uint8_t backup_debt_count;
    uint8_t backup_reserve_count;
    uint8_t reserve_count;
    uint8_t index;
    uint8_t round;
    uint8_t canceled_status;
    uint16_t check_count = 0U;
    uint16_t failure_count = 0U;
    /*
     * 自测会推进大量虚拟 RF 时间戳。从当前 HAL tick 之后 60 秒开始，
     * 避免测试结束后真实刷卡被 2.5 秒 RF 去抖窗口短暂拦截。
     */
    uint32_t now_ms = HAL_GetTick() + 60000U;
    const uint32_t base_epoch = 1806494400U;
    loan_persist_record_t owner_loan;
    loan_result_t action_result;
    uint32_t expected_expire;

#define RESERVE_TEST_CHECK(condition, label)                                     \
    do                                                                           \
    {                                                                            \
        check_count++;                                                           \
        if (!(condition))                                                        \
        {                                                                        \
            failure_count++;                                                     \
            printf("RESERVE_SELFTEST_FAIL item=%s line=%u\r\n",                  \
                   (label), (unsigned int)__LINE__);                             \
        }                                                                        \
    } while (0)

    backup_loan_count =
        loan_service_export_records(backup_loans, LOAN_MAX_RECORDS);
    backup_debt_count =
        loan_service_export_debts(backup_debts, LOAN_DEBT_MAX_READERS);
    backup_reserve_count =
        loan_service_export_reservations(backup_reserves,
                                         LOAN_RESERVE_MAX_ENTRIES);

    printf("RESERVE_SELFTEST_BEGIN backup loans=%u debts=%u reserves=%u\r\n",
           (unsigned int)backup_loan_count,
           (unsigned int)backup_debt_count,
           (unsigned int)backup_reserve_count);

    (void)memset(&owner_loan, 0, sizeof(owner_loan));
    owner_loan.used = 1U;
    (void)memcpy(owner_loan.book_uid, book_uid, LOAN_UID_LEN);
    (void)strncpy(owner_loan.book_id, "B000006",
                  sizeof(owner_loan.book_id) - 1U);
    (void)strncpy(owner_loan.owner_id, "RSELFOWN",
                  sizeof(owner_loan.owner_id) - 1U);
    owner_loan.borrow_tick = 1U;
    owner_loan.borrow_epoch = base_epoch;
    owner_loan.due_epoch = base_epoch + (60U * LOAN_SECONDS_PER_DAY);

    /* 用 10 个不同读者填满全局预约表，第 11 个读者二次确认时必须被拒绝。 */
    loan_service_import_records(&owner_loan, 1U);

    for (index = 1U; index <= LOAN_RESERVE_MAX_ENTRIES; index++)
    {
        char reader_id[LOAN_READER_ID_LEN];

        (void)snprintf(reader_id, sizeof(reader_id), "RT%02u",
                       (unsigned int)index);

        action_result = loan_service_request_reserve(
            book_uid, reader_id, now_ms, base_epoch);
        now_ms += 3000U;
        RESERVE_TEST_CHECK(
            action_result.code == LOAN_RESULT_RESERVE_CONFIRM_REQUIRED,
            "first_tap_confirm");

        action_result = loan_service_request_reserve(
            book_uid, reader_id, now_ms, base_epoch);
        now_ms += 3000U;
        RESERVE_TEST_CHECK(action_result.code == LOAN_RESULT_RESERVE_QUEUED,
                          "second_tap_queued");
        RESERVE_TEST_CHECK(action_result.queue_position == index,
                          "fifo_position");
    }

    reserve_count =
        loan_service_export_reservations(work_reserves,
                                         LOAN_RESERVE_MAX_ENTRIES);
    RESERVE_TEST_CHECK(reserve_count == LOAN_RESERVE_MAX_ENTRIES,
                       "full_count");

    for (index = 0U; index < LOAN_RESERVE_MAX_ENTRIES; index++)
    {
        char expected_reader[LOAN_READER_ID_LEN];

        (void)snprintf(expected_reader, sizeof(expected_reader), "RT%02u",
                       (unsigned int)(index + 1U));
        RESERVE_TEST_CHECK(
            strncmp(work_reserves[index].reader_id,
                    expected_reader,
                    LOAN_READER_ID_LEN) == 0,
            "fill_order");
        RESERVE_TEST_CHECK(
            work_reserves[index].status == LOAN_RESERVE_STATUS_QUEUED,
            "fill_status");
    }

    {
        char extra_reader[LOAN_READER_ID_LEN] = "RT11";

        action_result = loan_service_request_reserve(
            book_uid, extra_reader, now_ms, base_epoch);
        now_ms += 3000U;
        RESERVE_TEST_CHECK(
            action_result.code == LOAN_RESULT_RESERVE_CONFIRM_REQUIRED,
            "extra_first_confirm");

        action_result = loan_service_request_reserve(
            book_uid, extra_reader, now_ms, base_epoch);
        now_ms += 3000U;
        RESERVE_TEST_CHECK(action_result.code == LOAN_RESULT_RESERVE_DENIED,
                          "table_full_denied");

        reserve_count =
            loan_service_export_reservations(work_reserves,
                                             LOAN_RESERVE_MAX_ENTRIES);
        RESERVE_TEST_CHECK(reserve_count == LOAN_RESERVE_MAX_ENTRIES,
                           "denied_count_unchanged");
    }

    /* 删除中间的 RT05，后续记录必须整体前移。 */
    canceled_status = 0U;
    RESERVE_TEST_CHECK(
        loan_service_cancel_reservation("RT05", "B000006", base_epoch,
                                        &canceled_status) == 1U,
        "cancel_middle_found");
    RESERVE_TEST_CHECK(canceled_status == LOAN_RESERVE_STATUS_QUEUED,
                       "cancel_middle_status");

    reserve_count =
        loan_service_export_reservations(work_reserves,
                                         LOAN_RESERVE_MAX_ENTRIES);
    RESERVE_TEST_CHECK(reserve_count == 9U, "after_middle_delete_count");
    RESERVE_TEST_CHECK(
        strncmp(work_reserves[4].reader_id, "RT06",
                LOAN_READER_ID_LEN) == 0,
        "middle_delete_shift");

    /* 还书后 RT01 成为 HELD；取消 HELD 后 RT02 立即晋升。 */
    action_result = loan_service_return_book(book_uid, now_ms,
                                             base_epoch + 10U);
    now_ms += 3000U;
    RESERVE_TEST_CHECK(action_result.code == LOAN_RESULT_RETURN_OK,
                       "return_for_held");

    reserve_count =
        loan_service_export_reservations(work_reserves,
                                         LOAN_RESERVE_MAX_ENTRIES);
    expected_expire = base_epoch + 10U + LOAN_RESERVE_HOLD_SECONDS;
    RESERVE_TEST_CHECK(reserve_count == 9U, "held_promote_count");
    RESERVE_TEST_CHECK(
        strncmp(work_reserves[0].reader_id, "RT01",
                LOAN_READER_ID_LEN) == 0,
        "first_held_reader");
    RESERVE_TEST_CHECK(
        work_reserves[0].status == LOAN_RESERVE_STATUS_HELD,
        "first_held_status");
    RESERVE_TEST_CHECK(work_reserves[0].hold_epoch == base_epoch + 10U,
                       "first_held_epoch");
    RESERVE_TEST_CHECK(work_reserves[0].expire_epoch == expected_expire,
                       "first_held_expire");

    canceled_status = 0U;
    RESERVE_TEST_CHECK(
        loan_service_cancel_reservation("RT01", "B000006",
                                        base_epoch + 20U,
                                        &canceled_status) == 1U,
        "cancel_held_found");
    RESERVE_TEST_CHECK(canceled_status == LOAN_RESERVE_STATUS_HELD,
                       "cancel_held_status");

    reserve_count =
        loan_service_export_reservations(work_reserves,
                                         LOAN_RESERVE_MAX_ENTRIES);
    expected_expire = base_epoch + 20U + LOAN_RESERVE_HOLD_SECONDS;
    RESERVE_TEST_CHECK(reserve_count == 8U, "after_held_cancel_count");
    RESERVE_TEST_CHECK(
        strncmp(work_reserves[0].reader_id, "RT02",
                LOAN_READER_ID_LEN) == 0,
        "held_cancel_promote_reader");
    RESERVE_TEST_CHECK(
        work_reserves[0].status == LOAN_RESERVE_STATUS_HELD,
        "held_cancel_promote_status");
    RESERVE_TEST_CHECK(work_reserves[0].hold_epoch == base_epoch + 20U,
                       "held_cancel_promote_epoch");
    RESERVE_TEST_CHECK(work_reserves[0].expire_epoch == expected_expire,
                       "held_cancel_promote_expire");

    /* 连续取消当前 HELD，验证整条 FIFO 晋升链和最终清空。 */
    for (index = 0U; index < 8U; index++)
    {
        reserve_count =
            loan_service_export_reservations(work_reserves,
                                             LOAN_RESERVE_MAX_ENTRIES);
        RESERVE_TEST_CHECK(reserve_count == (uint8_t)(8U - index),
                          "chain_count_before_cancel");
        RESERVE_TEST_CHECK(
            strncmp(work_reserves[0].reader_id,
                    held_chain_after_middle_delete[index],
                    LOAN_READER_ID_LEN) == 0,
            "chain_reader_order");
        RESERVE_TEST_CHECK(
            work_reserves[0].status == LOAN_RESERVE_STATUS_HELD,
            "chain_status");

        canceled_status = 0U;
        RESERVE_TEST_CHECK(
            loan_service_cancel_reservation(
                held_chain_after_middle_delete[index],
                "B000006",
                base_epoch + 30U + index,
                &canceled_status) == 1U,
            "chain_cancel_found");
        RESERVE_TEST_CHECK(canceled_status == LOAN_RESERVE_STATUS_HELD,
                           "chain_cancel_status");
    }

    reserve_count =
        loan_service_export_reservations(work_reserves,
                                         LOAN_RESERVE_MAX_ENTRIES);
    RESERVE_TEST_CHECK(reserve_count == 0U, "chain_empty");

    /* 多轮填满并按两端交错顺序删除，检查计数和数组压缩是否漂移。 */
    for (round = 0U; round < 5U; round++)
    {
        loan_service_import_records(&owner_loan, 1U);

        for (index = 1U; index <= LOAN_RESERVE_MAX_ENTRIES; index++)
        {
            char reader_id[LOAN_READER_ID_LEN];

            (void)snprintf(reader_id, sizeof(reader_id), "RT%02u",
                           (unsigned int)index);
            (void)loan_service_request_reserve(
                book_uid, reader_id, now_ms, base_epoch);
            now_ms += 3000U;
            action_result = loan_service_request_reserve(
                book_uid, reader_id, now_ms, base_epoch);
            now_ms += 3000U;
            RESERVE_TEST_CHECK(
                action_result.code == LOAN_RESULT_RESERVE_QUEUED,
                "stress_fill");
        }

        for (index = 0U; index < LOAN_RESERVE_MAX_ENTRIES; index++)
        {
            char reader_id[LOAN_READER_ID_LEN];
            uint8_t expected_count;

            (void)snprintf(reader_id, sizeof(reader_id), "RT%02u",
                           (unsigned int)(remove_order[index] + 1U));
            canceled_status = 0U;
            RESERVE_TEST_CHECK(
                loan_service_cancel_reservation(reader_id, "B000006",
                                                base_epoch,
                                                &canceled_status) == 1U,
                "stress_cancel_found");
            RESERVE_TEST_CHECK(canceled_status ==
                                   LOAN_RESERVE_STATUS_QUEUED,
                               "stress_cancel_status");

            expected_count =
                (uint8_t)(LOAN_RESERVE_MAX_ENTRIES - index - 1U);
            reserve_count =
                loan_service_export_reservations(work_reserves,
                                                 LOAN_RESERVE_MAX_ENTRIES);
            RESERVE_TEST_CHECK(reserve_count == expected_count,
                               "stress_count_after_cancel");
        }
    }

    /* HELD 超时后，刷新函数应删除队首并提升下一位。 */
    loan_service_import_records(&owner_loan, 1U);
    for (index = 1U; index <= 3U; index++)
    {
        char reader_id[LOAN_READER_ID_LEN];

        (void)snprintf(reader_id, sizeof(reader_id), "RT%02u",
                       (unsigned int)index);
        (void)loan_service_request_reserve(book_uid, reader_id, now_ms,
                                           base_epoch);
        now_ms += 3000U;
        (void)loan_service_request_reserve(book_uid, reader_id, now_ms,
                                           base_epoch);
        now_ms += 3000U;
    }

    action_result = loan_service_return_book(book_uid, now_ms,
                                             base_epoch + 100U);
    now_ms += 3000U;
    RESERVE_TEST_CHECK(action_result.code == LOAN_RESULT_RETURN_OK,
                       "timeout_setup_return");

    {
        uint32_t timeout_epoch =
            base_epoch + 100U + LOAN_RESERVE_HOLD_SECONDS + 1U;
        uint8_t changed = loan_service_refresh_reservations(timeout_epoch);

        RESERVE_TEST_CHECK(changed == 1U, "timeout_refresh_changed");

        reserve_count =
            loan_service_export_reservations(work_reserves,
                                             LOAN_RESERVE_MAX_ENTRIES);
        RESERVE_TEST_CHECK(reserve_count == 2U, "timeout_promote_count");
        RESERVE_TEST_CHECK(
            strncmp(work_reserves[0].reader_id, "RT02",
                    LOAN_READER_ID_LEN) == 0,
            "timeout_promote_reader");
        RESERVE_TEST_CHECK(
            work_reserves[0].status == LOAN_RESERVE_STATUS_HELD,
            "timeout_promote_status");
        RESERVE_TEST_CHECK(
            work_reserves[0].hold_epoch == timeout_epoch,
            "timeout_promote_hold_epoch");
        RESERVE_TEST_CHECK(
            work_reserves[0].expire_epoch ==
                timeout_epoch + LOAN_RESERVE_HOLD_SECONDS,
            "timeout_promote_expire");
        RESERVE_TEST_CHECK(
            strncmp(work_reserves[1].reader_id, "RT03",
                    LOAN_READER_ID_LEN) == 0,
            "timeout_remaining_queue");
    }

    /* 恢复进入自测前的业务表；import_records 会先清空全部服务状态。 */
    loan_service_import_records(backup_loans, backup_loan_count);
    loan_service_import_debts(backup_debts, backup_debt_count);
    loan_service_import_reservations(backup_reserves, backup_reserve_count);

    printf("RESERVE_SELFTEST_RESTORE loans=%u debts=%u reserves=%u\r\n",
           (unsigned int)backup_loan_count,
           (unsigned int)backup_debt_count,
           (unsigned int)backup_reserve_count);
    printf("RESERVE_SELFTEST_END checks=%u failures=%u\r\n",
           (unsigned int)check_count,
           (unsigned int)failure_count);

#undef RESERVE_TEST_CHECK

    return (failure_count == 0U) ? 1U : 0U;
}
#endif /* LOAN_ENABLE_RESERVE_SELFTEST */

static void catalog_print_item(uint8_t index,
                               const book_catalog_item_t *item)
{
    uint8_t state = 0U;
    const char *state_text;

    if (item == 0)
    {
        return;
    }

    if (loan_service_get_book_state_by_id(item->book_id, &state) == 0U)
    {
        state_text = "UNKNOWN";
    }
    else
    {
        state_text = book_state_text(state);
    }

    printf("FIND_ITEM index=%u book=%s title=%s py=%s initials=%s "
           "author=%s call=%s shelf=%s state=%s\r\n",
           (unsigned int)index,
           item->book_id,
           item->title,
           item->pinyin,
           item->initials,
           item->author,
           item->call_no,
           item->shelf_code,
           state_text);
}

static void catalog_handle_find(const char *keyword)
{
    const book_catalog_item_t *matches[BOOK_CATALOG_MAX_ITEMS];
    uint8_t match_count;
    uint8_t index;

    match_count = book_catalog_search(keyword,
                                      matches,
                                      BOOK_CATALOG_MAX_ITEMS);

    printf("FIND_BEGIN keyword=%s count=%u max=%u "
           "note=SHELF_FROM_LAST_UPDATE\r\n",
           keyword,
           (unsigned int)match_count,
           (unsigned int)BOOK_CATALOG_MAX_ITEMS);

    for (index = 0U; index < match_count; index++)
    {
        catalog_print_item((uint8_t)(index + 1U), matches[index]);
    }

    if (match_count == 0U)
    {
        printf("FIND_NONE keyword=%s "
               "hint=TRY_BOOK_ID_OR_PINYIN_INITIALS\r\n",
               keyword);
    }

    printf("FIND_END\r\n");
}

static void catalog_handle_shelf(const char *book_id, uint8_t include_nav)
{
    const book_catalog_item_t *item;
    uint8_t state = 0U;
    const char *state_text;

    item = book_catalog_find_by_id(book_id);
    if (item == 0)
    {
        printf("SHELF_FAIL code=NOT_FOUND book=%s\r\n", book_id);
        return;
    }

    if (loan_service_get_book_state_by_id(item->book_id, &state) == 0U)
    {
        state_text = "UNKNOWN";
    }
    else
    {
        state_text = book_state_text(state);
    }

    if (include_nav != 0U)
    {
        printf("NAV_OK book=%s shelf=%s path=%s state=%s "
               "note=SHELF_POSITION_MAY_LAG\r\n",
               item->book_id,
               item->shelf_code,
               item->nav_path,
               state_text);
        library_nav_print_serial(item);
        {
            char nav_log[128];
            (void)snprintf(nav_log, sizeof(nav_log),
                           "NAV,%s,%s,source=SERIAL,state=%s",
                           item->book_id, item->shelf_code, state_text);
            (void)sdcard_append_line("NAVLOG.TXT", nav_log);
        }
    }
    else
    {
        printf("SHELF_OK book=%s title=%s call=%s shelf=%s state=%s "
               "note=SHELF_POSITION_MAY_LAG\r\n",
               item->book_id,
               item->title,
               item->call_no,
               item->shelf_code,
               state_text);
    }
}

/* ---------------- TF 卡串口命令与事件日志辅助 ---------------- */

static void sd_handle_test(void)
{
    sdcard_print_status();
    if (sdcard_selftest() != 0U)
    {
        printf("SD_TEST_OK file=SDTEST.TXT mirrored=LIBLOG.TXT\r\n");
    }
    else
    {
        printf("SD_TEST_FAIL state=%s hint=CHECK_FAT32_AND_CARD_SLOT\r\n",
               sdcard_state_text());
    }
}

static void sd_handle_log(const char *text)
{
    char timestamp[24];
    char line[220];

    if ((text == 0) || (text[0] == '\0'))
    {
        printf("SD_LOG_FAIL reason=EMPTY\r\n");
        return;
    }
    rtc_clock_format(timestamp, sizeof(timestamp), rtc_clock_now());
    (void)snprintf(line, sizeof(line), "%s,LOG,%s", timestamp, text);
    if (sdcard_append_line("LIBLOG.TXT", line) != 0U)
    {
        printf("SD_LOG_OK file=LIBLOG.TXT len=%u\r\n",
               (unsigned int)strlen(line));
    }
    else
    {
        printf("SD_LOG_FAIL state=%s\r\n", sdcard_state_text());
    }
}

static void sd_backup_append(char *buffer, uint32_t capacity, uint32_t *length,
                             const char *format, ...)
{
    va_list args;
    int written;

    if ((buffer == 0) || (length == 0) || (*length >= capacity))
    {
        return;
    }
    va_start(args, format);
    written = vsnprintf(buffer + *length, capacity - *length, format, args);
    va_end(args);
    if (written < 0)
    {
        return;
    }
    if ((uint32_t)written >= (capacity - *length))
    {
        *length = capacity - 1U;
    }
    else
    {
        *length += (uint32_t)written;
    }
}

static void sd_handle_backup(void)
{
    static loan_persist_record_t loans[LOAN_MAX_RECORDS];
    static loan_debt_record_t debts[LOAN_DEBT_MAX_READERS];
    static loan_reserve_record_t reserves[LOAN_RESERVE_MAX_ENTRIES];
    static loan_book_status_record_t book_states[LOAN_BOOK_STATUS_MAX_ENTRIES];
    static char buffer[3072];
    uint8_t loan_count;
    uint8_t debt_count;
    uint8_t reserve_count;
    uint8_t state_count;
    uint8_t index;
    uint8_t catalog_count;
    uint32_t length = 0U;

    if (sdcard_is_ready() == 0U)
    {
        printf("SD_BACKUP_FAIL state=%s\r\n", sdcard_state_text());
        return;
    }

    loan_count = loan_service_export_records(loans, LOAN_MAX_RECORDS);
    debt_count = loan_service_export_debts(debts, LOAN_DEBT_MAX_READERS);
    reserve_count = loan_service_export_reservations(
        reserves, LOAN_RESERVE_MAX_ENTRIES);
    state_count = loan_service_export_book_status(
        book_states, LOAN_BOOK_STATUS_MAX_ENTRIES);
    catalog_count = book_catalog_count();

    sd_backup_append(buffer, sizeof(buffer), &length,
                     "LIB_BACKUP epoch=%lu\r\n",
                     (unsigned long)rtc_clock_now());
    sd_backup_append(buffer, sizeof(buffer), &length,
                     "LOANS count=%u\r\n", (unsigned int)loan_count);
    for (index = 0U; index < loan_count; index++)
    {
        if (loans[index].used != 0U)
        {
            sd_backup_append(buffer, sizeof(buffer), &length,
                             "LOAN book=%s owner=%s borrow=%lu due=%lu renew=%u\r\n",
                             loans[index].book_id,
                             loans[index].owner_id,
                             (unsigned long)loans[index].borrow_epoch,
                             (unsigned long)loans[index].due_epoch,
                             (unsigned int)loans[index].renew_count);
        }
    }
    sd_backup_append(buffer, sizeof(buffer), &length,
                     "DEBTS count=%u\r\n", (unsigned int)debt_count);
    for (index = 0U; index < debt_count; index++)
    {
        if (debts[index].used != 0U)
        {
            sd_backup_append(buffer, sizeof(buffer), &length,
                             "DEBT reader=%s debt_x10=%lu\r\n",
                             debts[index].reader_id,
                             (unsigned long)debts[index].debt_x10);
        }
    }
    sd_backup_append(buffer, sizeof(buffer), &length,
                     "RESERVES count=%u\r\n", (unsigned int)reserve_count);
    for (index = 0U; index < reserve_count; index++)
    {
        if (reserves[index].used != 0U)
        {
            sd_backup_append(buffer, sizeof(buffer), &length,
                             "RESERVE book=%s reader=%s status=%u request=%lu hold=%lu expire=%lu\r\n",
                             reserves[index].book_id,
                             reserves[index].reader_id,
                             (unsigned int)reserves[index].status,
                             (unsigned long)reserves[index].request_epoch,
                             (unsigned long)reserves[index].hold_epoch,
                             (unsigned long)reserves[index].expire_epoch);
        }
    }
    sd_backup_append(buffer, sizeof(buffer), &length,
                     "BOOK_STATES count=%u\r\n", (unsigned int)state_count);
    for (index = 0U; index < state_count; index++)
    {
        if (book_states[index].used != 0U)
        {
            sd_backup_append(buffer, sizeof(buffer), &length,
                             "BOOK_STATE book=%s state=%u event=%u epoch=%lu\r\n",
                             book_states[index].book_id,
                             (unsigned int)book_states[index].state,
                             (unsigned int)book_states[index].last_event,
                             (unsigned long)book_states[index].update_epoch);
        }
    }
    sd_backup_append(buffer, sizeof(buffer), &length,
                     "CATALOG count=%u\r\n", (unsigned int)catalog_count);
    for (index = 0U; index < catalog_count; index++)
    {
        const book_catalog_item_t *item = book_catalog_get(index);
        uint8_t state = 0U;

        if (item == 0)
        {
            continue;
        }
        (void)loan_service_get_book_state_by_id(item->book_id, &state);
        sd_backup_append(buffer, sizeof(buffer), &length,
                         "BOOK id=%s call=%s shelf=%s state=%u title=%s\r\n",
                         item->book_id, item->call_no, item->shelf_code,
                         (unsigned int)state, item->title);
    }

    if (sdcard_write_text("BACKUP.TXT", buffer) != 0U)
    {
        printf("SD_BACKUP_OK file=BACKUP.TXT bytes=%u loans=%u debts=%u "
               "reserves=%u states=%u catalog=%u\r\n",
               (unsigned int)length,
               (unsigned int)loan_count,
               (unsigned int)debt_count,
               (unsigned int)reserve_count,
               (unsigned int)state_count,
               (unsigned int)catalog_count);
    }
    else
    {
        printf("SD_BACKUP_FAIL file=BACKUP.TXT state=%s\r\n",
               sdcard_state_text());
    }
}

static uint8_t sd_filename_valid(const char *filename)
{
    uint8_t index;
    uint32_t length;

    if ((filename == 0) || (filename[0] == '\0'))
    {
        return 0U;
    }
    length = (uint32_t)strlen(filename);
    if ((length < 3U) || (length > 12U))
    {
        return 0U;
    }
    for (index = 0U; index < length; index++)
    {
        char c = filename[index];

        if (!(((c >= 'A') && (c <= 'Z')) ||
              ((c >= '0') && (c <= '9')) || (c == '.') || (c == '_')))
        {
            return 0U;
        }
    }
    return 1U;
}

static void sd_handle_cat(const char *filename)
{
    static char read_buffer[1024];
    uint32_t read_len = 0U;

    if (sd_filename_valid(filename) == 0U)
    {
        printf("SD_CAT_FAIL reason=BAD_NAME usage=SD_CAT=LIBLOG.TXT\r\n");
        return;
    }
    if (sdcard_read_text(filename, read_buffer, sizeof(read_buffer),
                         &read_len) == 0U)
    {
        printf("SD_CAT_FAIL file=%s state=%s\r\n", filename,
               sdcard_state_text());
        return;
    }
    printf("SD_CAT_BEGIN file=%s len=%lu\r\n",
           filename, (unsigned long)read_len);
    printf("%s\r\n", read_buffer);
    printf("SD_CAT_END\r\n");
}

static const char *sd_loan_event_text(loan_result_code_t code)
{
    switch (code)
    {
    case LOAN_RESULT_BORROW_OK:
        return "BORROW_OK";
    case LOAN_RESULT_RETURN_OK:
        return "RETURN_OK";
    case LOAN_RESULT_RENEW_OK:
        return "RENEW_OK";
    case LOAN_RESULT_RESERVE_QUEUED:
        return "RESERVE_QUEUED";
    case LOAN_RESULT_RESERVE_HELD:
        return "RESERVE_HELD";
    case LOAN_RESULT_READER_OVERDUE:
        return "READER_OVERDUE";
    case LOAN_RESULT_READER_DEBT:
        return "READER_DEBT";
    case LOAN_RESULT_QUOTA_EXCEEDED:
        return "QUOTA_EXCEEDED";
    case LOAN_RESULT_ALREADY_LOANED:
        return "ALREADY_LOANED";
    case LOAN_RESULT_NOT_LOANED:
        return "NOT_LOANED";
    case LOAN_RESULT_BOOK_STATE_BLOCKED:
        return "BOOK_STATE_BLOCKED";
    case LOAN_RESULT_RENEW_LIMIT:
        return "RENEW_LIMIT";
    case LOAN_RESULT_RENEW_OVERDUE:
        return "RENEW_OVERDUE";
    case LOAN_RESULT_RENEW_DEBT:
        return "RENEW_DEBT";
    case LOAN_RESULT_RENEW_RESERVED:
        return "RENEW_RESERVED";
    case LOAN_RESULT_RESERVE_DUPLICATE:
        return "RESERVE_DUPLICATE";
    case LOAN_RESULT_RESERVE_DENIED:
        return "RESERVE_DENIED";
    case LOAN_RESULT_RF_GUARD:
        return "RF_GUARD";
    default:
        return "OTHER";
    }
}

static void sd_log_loan_result(uint32_t epoch, const loan_result_t *result)
{
    char timestamp[24];
    char line[220];
    const char *reader_text;

    if ((result == 0) || (result->code == LOAN_RESULT_NONE))
    {
        return;
    }
    if (result->reader_id[0] != '\0')
    {
        reader_text = result->reader_id;
    }
    else if (result->owner_id[0] != '\0')
    {
        reader_text = result->owner_id;
    }
    else
    {
        reader_text = "-";
    }
    rtc_clock_format(timestamp, sizeof(timestamp), epoch);
    (void)snprintf(line, sizeof(line),
                   "%s,LOAN,%s,book=%s,reader=%s,overdue_days=%u,"
                   "fine_x10=%lu,debt_x10=%lu,queue=%u",
                   timestamp,
                   sd_loan_event_text(result->code),
                   result->book_id,
                   reader_text,
                   (unsigned int)result->overdue_days,
                   (unsigned long)result->fine_x10,
                   (unsigned long)result->debt_x10,
                   (unsigned int)result->queue_position);
    (void)sdcard_append_line("LIBLOG.TXT", line);
}

/* 把用户输入的 AT 指令原样发到 USART3，按指令类型给不同等待时间。 */
static void esp_handle_user_cmd(const char *at_text)
{
    static char esp_resp[512];
    char esp_cmd[96];
    uint32_t timeout_ms = 2000U;
    uint8_t result;

    if (strstr(at_text, "CWJAP") != 0)
    {
        timeout_ms = 20000U; /* 连路由 + DHCP 可能要十几秒 */
    }
    else if (strstr(at_text, "CWLAP") != 0)
    {
        timeout_ms = 10000U;
    }
    else if (strstr(at_text, "CIPSTART") != 0)
    {
        timeout_ms = 12000U;
    }
    else if (strstr(at_text, "CIPMODE") != 0)
    {
        timeout_ms = 5000U;
    }
    else if (strstr(at_text, "RST") != 0)
    {
        timeout_ms = 5000U;
    }

    (void)snprintf(esp_cmd, sizeof(esp_cmd), "%s\r\n", at_text);
    printf("ESP_CMD_BEGIN timeout_ms=%lu text=", (unsigned long)timeout_ms);
    printf("%s\r\n", at_text);
    result = esp_at_command(esp_cmd, esp_resp, (uint16_t)sizeof(esp_resp), timeout_ms);
    printf("ESP_CMD_RESP len=%u text=\"%s\"\r\n",
           (unsigned int)strlen(esp_resp), esp_resp);
    if (result == 1U)
    {
        printf("ESP_CMD_RESULT=OK\r\n");
    }
    else if (result == 2U)
    {
        printf("ESP_CMD_RESULT=ERROR\r\n");
    }
    else
    {
        printf("ESP_CMD_RESULT=NO_REPLY_OR_BUSY\r\n");
    }
}

/* ESP-01S AT 指令测试：切换波特率并打印清洗后的响应（单行）。 */
static void esp_handle_at(const char *tag, uint32_t baud, const char *cmd)
{
    static char esp_resp[512];
    uint8_t result;

    esp_at_set_baud(baud);
    printf("%s_BEGIN baud=%lu cmd=%s\r\n", tag, (unsigned long)baud, cmd);
    result = esp_at_command(cmd, esp_resp, (uint16_t)sizeof(esp_resp), 1500U);
    printf("%s_RESP len=%u text=\"%s\"\r\n",
           tag, (unsigned int)strlen(esp_resp), esp_resp);
    if (result == 1U)
    {
        printf("%s_RESULT=OK\r\n", tag);
    }
    else if (result == 2U)
    {
        printf("%s_RESULT=ERROR\r\n", tag);
    }
    else
    {
        printf("%s_RESULT=NO_REPLY\r\n", tag);
    }
}

/* MQTT 串口命令入口（具体实现在 mqtt_app.c）。 */
static void mqtt_handle_connect(void)
{
    mqtt_app_connect();
}

static void mqtt_handle_publish(const char *payload)
{
    (void)mqtt_app_publish_text(payload);
}

static void mqtt_handle_ping(void)
{
    mqtt_app_ping();
}

static void mqtt_handle_status(void)
{
    printf("MQTT_STATUS connected=%u auto=%u queue_depth=%u consecutive_fail=%u last_ok_age_ms=%lu\r\n",
           (unsigned int)mqtt_app_is_connected(),
           (unsigned int)mqtt_app_auto_enabled(),
           (unsigned int)mqtt_app_queue_depth(),
           (unsigned int)mqtt_app_consecutive_fail(),
           (unsigned long)mqtt_app_last_ok_age_ms());
}

static void mqtt_handle_queue_list(void)
{
    mqtt_app_queue_dump();
}

static void mqtt_handle_queue_clear(void)
{
    mqtt_app_queue_clear();
}

static void hmac_handle_test(const char *text)
{
    char tag[17];
    hmac_crypto_reader_tag(text, tag);
    printf("HMAC_TEST input=%s tag=%s len=%u\r\n", text, tag,
           (unsigned int)strlen(tag));
}

static void hmac_handle_selftest(void)
{
    printf("HMAC_SELFTEST result=%s\r\n",
           (hmac_crypto_selftest() != 0U) ? "PASS" : "FAIL");
}

/*
 * 演示串口命令（中断接收 + 主循环解析）：
 *   E=<朴素秒>                         校时
 *   FINE?<读者ID>                      查询欠款
 *   FINE_CLEAR=<读者ID>                演示清零
 *   RESERVE_LIST                       查询预约表
 *   RESERVE_CANCEL=<读者ID>,<图书ID>   取消预约，例如 RESERVE_CANCEL=R2026002,B000006
 *   BOOK_LIST                          查询六本演示书的当前六态
 *   FIND=<书名/拼音/首字母/索书号>      检索演示书目与架位
 *   SHELF=<图书ID>                     查询索书号、架位和在馆状态
 *   NAV=<图书ID>                       文字导航 + 室内平面图 BFS 路径
 *   SD_STATUS                         查询 TF 卡挂载状态/容量/总线宽度
 *   SD_INIT                           重新初始化 TF 卡（插卡后不重启也可重试）
 *   SD_TEST                           写 SDTEST.TXT→回读比对→追加到 LIBLOG.TXT
 *   SD_LIST                           列出 TF 卡根目录 8.3 文件
 *   SD_BACKUP                         把借阅/欠款/预约/图书状态/书目备份到 BACKUP.TXT
 *   SD_LOG=<文本>                      把带 RTC 时间的一行追加到 LIBLOG.TXT
 *   SD_CAT=<8.3文件名>                 读回 TF 卡文件内容到串口，例如 SD_CAT=LIBLOG.TXT
 *   ESP_AT                             USART3 向 ESP-01S 发 AT（115200）
 *   ESP_AT9600                         同上，改用 9600 波特率排查
 *   ESP_GMR                            查询 ESP-01S AT 固件版本
 *   ESP_CMD=<AT指令>                   原样发送任意 AT 指令，例如 ESP_CMD=AT+CWMODE=1
 *   MQTT_CONN                          连接 broker.emqx.io 并完成 MQTT CONNECT
 *   MQTT_PUB=<文本>                    向 library/event 发布一条 QoS0 消息
 *   MQTT_PING                          发送 MQTT PINGREQ 并等待 PINGRESP
 *   MQTT_STATUS                        查询 MQTT 连接/自动重连/队列深度/连续失败次数
 *   MQTT_QUEUE_LIST                    查看待补传的离线事件队列
 *   MQTT_QUEUE_CLEAR                   清空离线事件队列（测试维护用）
 *   HMAC_TEST=<文本>                   计算文本的读者脱敏标识（HMAC-SHA256 截断 16 hex）
 *   HMAC_SELFTEST                      用 RFC 4231 测试向量验证 HMAC-SHA256 实现
 *   （事件先入 Flash 队列再发送；断网时自动留队，重连后按事件号顺序补传；
 *     开启自动重连后掉线按 1/2/4/8/16/30 秒退避重连，心跳 30 秒一条）
 *   LOST_SUSPECT                       查询逾期满 60 天的疑似遗失清单
 *   AUDIT_LIST                         查询最近管理员操作审计记录
 *   FOLLOWUP=<图书ID>,REMIND           记录已催还，7 天后再次跟进
 *   FOLLOWUP=<图书ID>,UNREACHABLE      记录无法联系，7 天后再次跟进
 *   FOLLOWUP=<图书ID>,PROMISE,<3|7|15> 记录读者承诺归还日期
 *   BOOK_STATUS=<图书ID>,<事件>        LOST/DAMAGE/DAMAGE_RETURN/REPAIR/SCRAP/RELIST/FOUND
 *   RESERVE_SELFTEST                   预约表满/FIFO/晋升 RAM 自测（编译开关控制）
 */
static void serial_command_poll(void)
{
    static char command_line[96];
    static uint8_t command_length = 0U;
    uint8_t received_byte;

    while (uart_rx_pop(&received_byte) != 0U)
    {
        char received = (char)received_byte;

        if ((received == '\r') || (received == '\n'))
        {
            if ((command_length >= 3U) &&
                (command_line[0] == 'E') &&
                (command_line[1] == '='))
            {
                uint32_t target_epoch = 0U;
                uint8_t index;
                uint8_t valid = 1U;

                for (index = 2U; index < command_length; index++)
                {
                    if ((command_line[index] < '0') ||
                        (command_line[index] > '9'))
                    {
                        valid = 0U;
                        break;
                    }

                    target_epoch = (target_epoch * 10U) +
                                   (uint32_t)(command_line[index] - '0');
                }

                if ((valid != 0U) &&
                    (rtc_clock_set_epoch(target_epoch) != 0U))
                {
                    printf("RTC_SET_OK epoch=%lu\r\n",
                           (unsigned long)target_epoch);
                }
                else
                {
                    printf("RTC_SET_FAIL epoch=%lu\r\n",
                           (unsigned long)target_epoch);
                }
            }
            else if ((command_length > 5U) &&
                     (strncmp(command_line, "FINE?", 5U) == 0))
            {
                const char *query_reader_id = &command_line[5];
                uint32_t debt_x10 = loan_service_get_debt(query_reader_id);

                printf("FINE_QUERY reader=%s debt_x10=%lu debt=%lu.%lu block_x10=%u\r\n",
                       query_reader_id,
                       (unsigned long)debt_x10,
                       (unsigned long)(debt_x10 / 10U),
                       (unsigned long)(debt_x10 % 10U),
                       (unsigned int)LOAN_DEBT_BLOCK_X10);
            }
            else if ((command_length > 11U) &&
                     (strncmp(command_line, "FINE_CLEAR=", 11U) == 0))
            {
                const char *clear_reader_id = &command_line[11];

                (void)strncpy(s_debt_clear_request,
                              clear_reader_id,
                              sizeof(s_debt_clear_request) - 1U);
                s_debt_clear_request[sizeof(s_debt_clear_request) - 1U] = '\0';
                s_debt_clear_pending = 1U;
                printf("FINE_CLEAR_ACCEPTED reader=%s\r\n",
                       s_debt_clear_request);
            }
            else if ((command_length == 12U) &&
                     (strcmp(command_line, "RESERVE_LIST") == 0))
            {
                s_reserve_list_pending = 1U;
                printf("RESERVE_LIST_ACCEPTED\r\n");
            }
#if (LOAN_ENABLE_RESERVE_SELFTEST != 0)
            else if ((command_length == 16U) &&
                     (strcmp(command_line, "RESERVE_SELFTEST") == 0))
            {
                (void)reserve_selftest_run();
            }
#endif
            else if ((command_length > 15U) &&
                     (strncmp(command_line, "RESERVE_CANCEL=", 15U) == 0))
            {
                const char *payload = &command_line[15];
                const char *comma = strchr(payload, ',');

                if ((comma != 0) &&
                    (comma != payload) &&
                    (*(comma + 1) != '\0') &&
                    ((uintptr_t)(comma - payload) <
                     sizeof(s_reserve_cancel_reader)))
                {
                    uint32_t reader_len = (uint32_t)(comma - payload);

                    (void)memcpy(s_reserve_cancel_reader,
                                 payload,
                                 reader_len);
                    s_reserve_cancel_reader[reader_len] = '\0';
                    (void)strncpy(s_reserve_cancel_book,
                                  comma + 1,
                                  sizeof(s_reserve_cancel_book) - 1U);
                    s_reserve_cancel_book[sizeof(s_reserve_cancel_book) - 1U] =
                        '\0';
                    s_reserve_cancel_pending = 1U;

                    printf("RESERVE_CANCEL_ACCEPTED reader=%s book=%s\r\n",
                           s_reserve_cancel_reader,
                           s_reserve_cancel_book);
                }
                else
                {
                    printf("RESERVE_CANCEL_BAD_FORMAT "
                           "usage=RESERVE_CANCEL=R2026002,B000006\r\n");
                }
            }
            else if ((command_length == 9U) &&
                     (strcmp(command_line, "BOOK_LIST") == 0))
            {
                s_book_list_pending = 1U;
                printf("BOOK_LIST_ACCEPTED\r\n");
            }
            else if ((command_length >= 5U) &&
                     (strncmp(command_line, "FIND=", 5U) == 0))
            {
                catalog_handle_find(&command_line[5]);
            }
            else if ((command_length > 6U) &&
                     (strncmp(command_line, "SHELF=", 6U) == 0))
            {
                catalog_handle_shelf(&command_line[6], 0U);
            }
            else if ((command_length > 4U) &&
                     (strncmp(command_line, "NAV=", 4U) == 0))
            {
                catalog_handle_shelf(&command_line[4], 1U);
            }
            else if ((command_length == 9U) &&
                     (strcmp(command_line, "SD_STATUS") == 0))
            {
                sdcard_print_status();
            }
            else if ((command_length == 7U) &&
                     (strcmp(command_line, "SD_INIT") == 0))
            {
                (void)sdcard_init();
                sdcard_print_status();
            }
            else if ((command_length == 7U) &&
                     (strcmp(command_line, "SD_TEST") == 0))
            {
                sd_handle_test();
            }
            else if ((command_length == 7U) &&
                     (strcmp(command_line, "SD_LIST") == 0))
            {
                sdcard_list_files();
            }
            else if ((command_length == 9U) &&
                     (strcmp(command_line, "SD_BACKUP") == 0))
            {
                sd_handle_backup();
            }
            else if ((command_length > 7U) &&
                     (strncmp(command_line, "SD_LOG=", 7U) == 0))
            {
                sd_handle_log(&command_line[7]);
            }
            else if ((command_length > 7U) &&
                     (strncmp(command_line, "SD_CAT=", 7U) == 0))
            {
                sd_handle_cat(&command_line[7]);
            }
            else if ((command_length == 6U) &&
                     (strcmp(command_line, "ESP_AT") == 0))
            {
                esp_handle_at("ESP_AT", 115200U, "AT\r\n");
            }
            else if ((command_length == 10U) &&
                     (strcmp(command_line, "ESP_AT9600") == 0))
            {
                esp_handle_at("ESP_AT9600", 9600U, "AT\r\n");
            }
            else if ((command_length == 7U) &&
                     (strcmp(command_line, "ESP_GMR") == 0))
            {
                esp_handle_at("ESP_GMR", 115200U, "AT+GMR\r\n");
            }
            else if ((command_length > 8U) &&
                     (strncmp(command_line, "ESP_CMD=", 8U) == 0))
            {
                esp_handle_user_cmd(&command_line[8]);
            }
            else if ((command_length == 9U) &&
                     (strcmp(command_line, "MQTT_CONN") == 0))
            {
                mqtt_handle_connect();
            }
            else if ((command_length > 9U) &&
                     (strncmp(command_line, "MQTT_PUB=", 9U) == 0))
            {
                mqtt_handle_publish(&command_line[9]);
            }
            else if ((command_length == 9U) &&
                     (strcmp(command_line, "MQTT_PING") == 0))
            {
                mqtt_handle_ping();
            }
            else if ((command_length == 11U) &&
                     (strcmp(command_line, "MQTT_STATUS") == 0))
            {
                mqtt_handle_status();
            }
            else if ((command_length == 15U) &&
                     (strcmp(command_line, "MQTT_QUEUE_LIST") == 0))
            {
                mqtt_handle_queue_list();
            }
            else if ((command_length == 16U) &&
                     (strcmp(command_line, "MQTT_QUEUE_CLEAR") == 0))
            {
                mqtt_handle_queue_clear();
            }
            else if ((command_length > 10U) &&
                     (strncmp(command_line, "HMAC_TEST=", 10U) == 0))
            {
                hmac_handle_test(&command_line[10]);
            }
            else if ((command_length == 13U) &&
                     (strcmp(command_line, "HMAC_SELFTEST") == 0))
            {
                hmac_handle_selftest();
            }
            else if ((command_length == 12U) &&
                     (strcmp(command_line, "AES_SELFTEST") == 0))
            {
                printf("AES_SELFTEST result=%s vector=FIPS197_C1 ctr=ROUNDTRIP\r\n",
                       (aes_crypto_selftest() != 0U) ? "PASS" : "FAIL");
            }
            else if ((command_length == 9U) &&
                     (strcmp(command_line, "FLASH_RAW") == 0))
            {
                loan_storage_dump_raw();
            }
            else if ((command_length == 12U) &&
                     (strcmp(command_line, "LOST_SUSPECT") == 0))
            {
                s_lost_suspect_pending = 1U;
                printf("LOST_SUSPECT_ACCEPTED\r\n");
            }
            else if ((command_length == 10U) &&
                     (strcmp(command_line, "AUDIT_LIST") == 0))
            {
                s_audit_list_pending = 1U;
                printf("AUDIT_LIST_ACCEPTED\r\n");
            }
            else if ((command_length > 9U) &&
                     (strncmp(command_line, "FOLLOWUP=", 9U) == 0))
            {
                const char *payload = &command_line[9];
                const char *first_comma = strchr(payload, ',');
                char parsed_book_id[LOAN_BOOK_ID_LEN] = {0};
                uint32_t id_length;
                uint8_t parsed_action = 0U;
                uint16_t parsed_days = 0U;
                uint8_t parse_ok = 1U;

                if ((first_comma == 0) || (first_comma == payload) ||
                    (*(first_comma + 1) == '\0'))
                {
                    parse_ok = 0U;
                }
                else
                {
                    id_length = (uint32_t)(first_comma - payload);
                    if (id_length >= sizeof(parsed_book_id))
                    {
                        id_length = sizeof(parsed_book_id) - 1U;
                    }
                    (void)memcpy(parsed_book_id, payload, id_length);
                    parsed_book_id[id_length] = '\0';

                    if (strcmp(first_comma + 1, "REMIND") == 0)
                    {
                        parsed_action = LOAN_FOLLOWUP_ACTION_REMIND;
                    }
                    else if (strcmp(first_comma + 1, "UNREACHABLE") == 0)
                    {
                        parsed_action = LOAN_FOLLOWUP_ACTION_UNREACHABLE;
                    }
                    else
                    {
                        const char *second_comma = strchr(first_comma + 1, ',');

                        if ((second_comma != 0) &&
                            (strncmp(first_comma + 1, "PROMISE", 7U) == 0) &&
                            (*(first_comma + 8) == ',') &&
                            (*(second_comma + 1) != '\0'))
                        {
                            const char *digit = second_comma + 1U;

                            parsed_action = LOAN_FOLLOWUP_ACTION_PROMISE;
                            while (*digit != '\0')
                            {
                                if ((*digit < '0') || (*digit > '9'))
                                {
                                    parse_ok = 0U;
                                    break;
                                }
                                parsed_days = (uint16_t)(
                                    (parsed_days * 10U) +
                                    (uint16_t)(*digit - '0'));
                                digit++;
                            }

                            if ((parsed_days != 3U) &&
                                (parsed_days != 7U) &&
                                (parsed_days != 15U))
                            {
                                parse_ok = 0U;
                            }
                        }
                        else
                        {
                            parse_ok = 0U;
                        }
                    }
                }

                if ((parse_ok == 0U) || (parsed_action == 0U))
                {
                    printf("FOLLOWUP_BAD_FORMAT "
                           "usage=FOLLOWUP=B000006,REMIND or "
                           "FOLLOWUP=B000006,PROMISE,7\r\n");
                }
                else
                {
                    (void)strncpy(s_followup_book_id, parsed_book_id,
                                  sizeof(s_followup_book_id) - 1U);
                    s_followup_book_id[sizeof(s_followup_book_id) - 1U] = '\0';
                    s_followup_action = parsed_action;
                    s_followup_days = parsed_days;
                    s_followup_pending = 1U;
                    printf("FOLLOWUP_ACCEPTED book=%s action=%u days=%u\r\n",
                           s_followup_book_id,
                           (unsigned int)s_followup_action,
                           (unsigned int)s_followup_days);
                }
            }
            else if ((command_length > 13U) &&
                     (strncmp(command_line, "BOOK_STATUS=", 12U) == 0))
            {
                const char *payload = &command_line[12];
                const char *comma = strchr(payload, ',');
                char parsed_book_id[LOAN_BOOK_ID_LEN] = {0};
                const char *event_text;
                uint8_t parsed_event = 0U;
                uint32_t id_length;

                if ((comma == 0) || (comma == payload) ||
                    (*(comma + 1) == '\0'))
                {
                    printf("BOOK_STATUS_BAD_FORMAT "
                           "usage=BOOK_STATUS=B000006,LOST\r\n");
                }
                else
                {
                    id_length = (uint32_t)(comma - payload);
                    if (id_length >= sizeof(parsed_book_id))
                    {
                        id_length = sizeof(parsed_book_id) - 1U;
                    }
                    (void)memcpy(parsed_book_id, payload, id_length);
                    parsed_book_id[id_length] = '\0';
                    event_text = comma + 1U;

                    if (strcmp(event_text, "LOST") == 0)
                    {
                        parsed_event = LOAN_BOOK_EVENT_LOST;
                    }
                    else if (strcmp(event_text, "DAMAGE") == 0)
                    {
                        parsed_event = LOAN_BOOK_EVENT_DAMAGE;
                    }
                    else if (strcmp(event_text, "DAMAGE_RETURN") == 0)
                    {
                        parsed_event = LOAN_BOOK_EVENT_DAMAGE_RETURN;
                    }
                    else if (strcmp(event_text, "REPAIR") == 0)
                    {
                        parsed_event = LOAN_BOOK_EVENT_REPAIR;
                    }
                    else if (strcmp(event_text, "SCRAP") == 0)
                    {
                        parsed_event = LOAN_BOOK_EVENT_SCRAP;
                    }
                    else if (strcmp(event_text, "RELIST") == 0)
                    {
                        parsed_event = LOAN_BOOK_EVENT_RELIST;
                    }
                    else if (strcmp(event_text, "FOUND") == 0)
                    {
                        parsed_event = LOAN_BOOK_EVENT_FOUND;
                    }

                    if (parsed_event == 0U)
                    {
                        printf("BOOK_STATUS_BAD_EVENT "
                               "events=LOST,DAMAGE,DAMAGE_RETURN,REPAIR,"
                               "SCRAP,RELIST,FOUND\r\n");
                    }
                    else
                    {
                        (void)strncpy(s_book_admin_id, parsed_book_id,
                                      sizeof(s_book_admin_id) - 1U);
                        s_book_admin_id[sizeof(s_book_admin_id) - 1U] = '\0';
                        s_book_admin_event = parsed_event;
                        s_book_admin_pending = 1U;
                        printf("BOOK_STATUS_ACCEPTED book=%s event=%s\r\n",
                               s_book_admin_id, event_text);
                    }
                }
            }

            command_length = 0U;
            command_line[0] = '\0';
        }
        else if (command_length < (sizeof(command_line) - 1U))
        {
            command_line[command_length] = received;
            command_length++;
            command_line[command_length] = '\0';
        }
        else
        {
            command_length = 0U;
        }
    }
}

static const char *book_state_text(uint8_t state)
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

static const char *followup_state_text(uint8_t state)
{
    switch (state)
    {
    case LOAN_FOLLOWUP_REMINDING:
        return "REMINDING";
    case LOAN_FOLLOWUP_PROMISED:
        return "PROMISED";
    case LOAN_FOLLOWUP_UNREACHABLE:
        return "UNREACHABLE";
    case LOAN_FOLLOWUP_NONE:
    default:
        return "NONE";
    }
}

static const char *audit_type_text(uint8_t type)
{
    switch (type)
    {
    case LOAN_AUDIT_FOLLOWUP:
        return "FOLLOWUP";
    case LOAN_AUDIT_FINE_CLEAR:
        return "FINE_CLEAR";
    case LOAN_AUDIT_BOOK_EVENT:
        return "BOOK_EVENT";
    case LOAN_AUDIT_QUERY:
        return "QUERY";
    default:
        return "UNKNOWN";
    }
}

/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{

  /* USER CODE BEGIN 1 */

  /* USER CODE END 1 */

  /* MCU Configuration--------------------------------------------------------*/

  /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
  HAL_Init();

  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* Configure the system clock */
  SystemClock_Config();

  /* USER CODE BEGIN SysInit */

  /* USER CODE END SysInit */

  /* Initialize all configured peripherals */
  MX_GPIO_Init();
  MX_USART1_UART_Init();

  /* USER CODE BEGIN 2 */
  /* 关闭标准输出缓冲，让 printf 内容立即从串口发出。 */
  setvbuf(stdout, NULL, _IONBF, 0);
  uart_rx_ring_init();
  beep_init();
  printf("STEP1 PRINTF START\r\n");
  printf("UART_RX_RING_READY size=%u\r\n", (unsigned int)UART_RX_RING_SIZE);
  esp_at_init();
  printf("ESP_UART3_READY tx=PB10 rx=PB11 baud=115200\r\n");
  mqtt_app_init();
  hmac_crypto_init();
  printf("HMAC_INIT selftest=%s\r\n",
         (hmac_crypto_selftest() != 0U) ? "PASS" : "FAIL");
  aes_crypto_init();
  printf("AES_INIT selftest=%s store=AES-128-CTR mqtt=AES-128-CTR\r\n",
         (aes_crypto_selftest() != 0U) ? "PASS" : "FAIL");

  uint8_t rtc_source = rtc_clock_init();
  printf("[%lu ms] RTC_INIT source=%u epoch=%lu\r\n",
         (unsigned long)HAL_GetTick(),
         (unsigned int)rtc_source,
         (unsigned long)rtc_clock_now());

  delay_init(72);
  lcd_init();
  lcd_clear(WHITE);
  lcd_show_string(20, 30, 200, 16, 16, "STEP2 LCD TEST", RED);
  lcd_show_string(20, 55, 200, 16, 16, "STM32F103ZET6", BLUE);
  /* y=80 作状态栏：由主循环按 MQTT 在线状态刷新 ONLINE/OFFLINE（FR-H03）。 */
  lcd_show_string(20, 80, 200, 16, 16, "NET:OFFLINE", RED);
  printf("LCD INIT DONE, ID=0x%04X\r\n", (unsigned int)lcddev.id);

  rc522_init();
  uint8_t rc522_version = rc522_read_version();
  uint8_t rc522_uid[4] = {0};
  uint8_t rc522_fifo_data[8] = {0};
  uint8_t rc522_fifo_level;
  uint8_t fifo_index;
  char rc522_line[24];
  char rc522_uid_line[32];
  char rc522_status_line[32];
  char rc522_auth_line[32];
  char rc522_action_line[32];
  char rc522_info_line[32];
  char rtc_time_line[32];
  char loan_time_line[32];
  char loan_extra_line[40];
  char key_test_line[32];
  char current_reader_id[LOAN_READER_ID_LEN] = {0};
  uint8_t current_reader_type = LOAN_READER_STUDENT;
  loan_persist_record_t loan_snapshot[LOAN_MAX_RECORDS];
  loan_debt_record_t debt_snapshot[LOAN_DEBT_MAX_READERS];
  loan_reserve_record_t reserve_snapshot[LOAN_RESERVE_MAX_ENTRIES];
  loan_book_status_record_t book_status_snapshot[LOAN_BOOK_STATUS_MAX_ENTRIES];
  loan_lost_suspect_t lost_suspects[LOAN_MAX_RECORDS];
  (void)snprintf(rc522_line, sizeof(rc522_line), "RC522 VER:0x%02X", rc522_version);
  lcd_show_string(20, 110, 220, 16, 16, rc522_line, BLACK);
  lcd_show_string(20, 130, 220, 16, 16, "UID: -- -- -- --  ", BLUE);
  lcd_show_string(20, 150, 220, 16, 16, "CNT:000 STATE:WAIT", DARKBLUE);
  (void)snprintf(rc522_auth_line, sizeof(rc522_auth_line), "CARD:%-17s", "WAIT CARD");
  lcd_show_string(20, 170, 220, 16, 16, rc522_auth_line, DARKBLUE);
  (void)snprintf(rc522_action_line, sizeof(rc522_action_line), "ACT:%-23s", "WAIT READER");
  lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, DARKBLUE);
  (void)snprintf(rc522_info_line, sizeof(rc522_info_line), "INFO:%-22s", "THEN SCAN BOOK");
  lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, DARKBLUE);
  rtc_clock_format(rtc_time_line, sizeof(rtc_time_line), rtc_clock_now());
  lcd_show_string(20, 230, 220, 16, 16, rtc_time_line, BLACK);
  (void)snprintf(loan_time_line, sizeof(loan_time_line), "LAST:--");
  lcd_show_string(20, 250, 220, 16, 16, loan_time_line, DARKBLUE);
  (void)snprintf(loan_extra_line, sizeof(loan_extra_line), "DUE:--");
  lcd_show_string(20, 270, 220, 16, 16, loan_extra_line, DARKBLUE);
  board_keys_init();
  (void)snprintf(key_test_line, sizeof(key_test_line), "K0:ADMIN K1:SEARCH");
  lcd_show_string(20, 290, 220, 16, 16, key_test_line, MAGENTA);
  loan_service_init();

  {
    loan_persist_record_t stored_records[LOAN_MAX_RECORDS];
    loan_debt_record_t stored_debts[LOAN_DEBT_MAX_READERS];
    static loan_reserve_record_t stored_reserves[LOAN_RESERVE_MAX_ENTRIES];
    loan_book_status_record_t stored_book_statuses[LOAN_BOOK_STATUS_MAX_ENTRIES];
    uint32_t stored_sequence = 0U;
    uint8_t restored_count;
    uint8_t restored_debt_count = 0U;
    uint8_t restored_reserve_count = 0U;
    uint8_t restored_book_status_count = 0U;
    uint8_t restored_audit_count = 0U;

    restored_count = loan_storage_load_all(
        stored_records,
        LOAN_MAX_RECORDS,
        stored_debts,
        LOAN_DEBT_MAX_READERS,
        stored_reserves,
        LOAN_RESERVE_MAX_ENTRIES,
        stored_book_statuses,
        LOAN_BOOK_STATUS_MAX_ENTRIES,
        &stored_sequence,
        &restored_debt_count,
        &restored_reserve_count,
        &restored_book_status_count);
    if (restored_count > 0U)
    {
      loan_service_import_records(stored_records, restored_count);
    }
    loan_service_import_debts(stored_debts, restored_debt_count);
    loan_service_import_reservations(stored_reserves, restored_reserve_count);
    loan_service_import_book_status(stored_book_statuses,
                                    restored_book_status_count);
    restored_audit_count = loan_storage_replay_audits();

    (void)snprintf(rc522_info_line,
                   sizeof(rc522_info_line),
                   "INFO:FLASH LOAN:%-8u",
                   (unsigned int)restored_count);
    lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, DARKBLUE);
    printf("[%lu ms] FLASH_LOAD count=%u debt_count=%u reserve_count=%u book_state_count=%u audit_count=%u seq=%lu\r\n",
           (unsigned long)HAL_GetTick(),
           (unsigned int)restored_count,
           (unsigned int)restored_debt_count,
           (unsigned int)restored_reserve_count,
           (unsigned int)restored_book_status_count,
           (unsigned int)restored_audit_count,
           (unsigned long)stored_sequence);

    {
      uint8_t health_a = 0U;
      uint8_t health_b = 0U;
      uint8_t health_fallback = 0U;
      uint8_t health_source = 0U;
      const char *state_text_a;
      const char *state_text_b;
      const char *source_text;

      (void)loan_storage_get_health(&health_a, &health_b,
                                    &health_fallback, &health_source);
      state_text_a = (health_a == 1U) ? "VALID"
                      : ((health_a == 2U) ? "CORRUPT" : "ERASED");
      state_text_b = (health_b == 1U) ? "VALID"
                      : ((health_b == 2U) ? "CORRUPT" : "ERASED");
      source_text = (health_source == 0U) ? "A"
                    : ((health_source == 1U) ? "B" : "NONE");
      printf("[%lu ms] FLASH_HEALTH page_a=%s page_b=%s source=%s fallback_used=%u\r\n",
             (unsigned long)HAL_GetTick(),
             state_text_a,
             state_text_b,
             source_text,
             (unsigned int)health_fallback);
      if (health_fallback != 0U)
      {
        printf("[%lu ms] FLASH_RECOVER_WARN backup_page_used=1 note=LAST_POWER_LOSS_DURING_SAVE_LOADED_PREVIOUS_GOOD_PAGE\r\n",
               (unsigned long)HAL_GetTick());
        (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                       "INFO:RECOVERED BK");
        lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, RED);
      }
      if ((health_a == 2U) || (health_b == 2U))
      {
        printf("[%lu ms] FLASH_RECOVER_WARN corrupt_page=%s note=PREVIOUS_SAVE_INTERRUPTED\r\n",
               (unsigned long)HAL_GetTick(),
               (health_a == 2U) ? "A" : "B");
      }
    }
  }

  printf("RC522 VERSION=0x%02X\r\n", rc522_version);
  printf("RC522 CFG TX=0x%02X ASK=0x%02X MODE=0x%02X RF=0x%02X TM=0x%02X TP=0x%02X TR=%02X%02X\r\n",
         rc522_read_reg(RC522_TX_CONTROL_REG),
         rc522_read_reg(RC522_TX_ASK_REG),
         rc522_read_reg(RC522_MODE_REG),
         rc522_read_reg(RC522_RF_CFG_REG),
         rc522_read_reg(RC522_T_MODE_REG),
         rc522_read_reg(RC522_T_PRESCALER_REG),
         rc522_read_reg(RC522_T_RELOAD_H_REG),
         rc522_read_reg(RC522_T_RELOAD_L_REG));

  rc522_fifo_level = rc522_fifo_selftest(rc522_fifo_data);
  printf("RC522 FIFO TEST N=%u D=", (unsigned int)rc522_fifo_level);
  for (fifo_index = 0U; fifo_index < rc522_fifo_level && fifo_index < 8U; fifo_index++)
  {
    printf("%02X ", rc522_fifo_data[fifo_index]);
  }
  printf("\r\n");

  /* TF 卡 SDIO + FatFs 初始化：插卡且为 FAT32/FAT16 时挂载成功；无卡不影响原有业务。 */
  (void)sdcard_init();
  sdcard_print_status();
  printf("[%lu ms] SD_INIT_DONE ready=%u state=%s\r\n",
         (unsigned long)HAL_GetTick(),
         (unsigned int)sdcard_is_ready(),
         sdcard_state_text());
  /* USER CODE END 2 */

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */
  while (1)
  {
    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */
    static uint32_t last_led_tick = 0U;
    static uint32_t last_poll_tick = 0U;
    static uint8_t led_state = 0U;
    static uint8_t no_card_count = 0U;
    static uint8_t has_display_uid = 0U;
    static uint8_t card_live = 0U;
    static uint8_t tap_armed = 1U;
    static uint8_t borrow_session = 0U;
    static uint8_t ui_state = 0U;
    static uint8_t last_uid[4] = {0U, 0U, 0U, 0U};
    static uint32_t uid_event_count = 0U;
    static uint16_t anti_fail_count = 0U;
    static uint32_t hard_reset_count = 0U;
    static uint32_t last_diag_log_tick = 0U;
    static uint8_t version_divider = 0U;
    static uint8_t error_log_divider = 0U;
    static uint32_t last_rtc_lcd_second = 0xFFFFFFFFU;
    static uint8_t last_net_online = 0xFFU;
    static uint8_t search_was_active = 0U;
    static uint8_t admin_was_active = 0U;

    rc522_diag_t diag = {0};
    rc522_diag_t anti_diag = {0};
    rc522_result_t anti_result;
    uint32_t now_tick;
    uint32_t now_epoch;
    uint8_t diag_index;
    uint8_t bcc_received = 0U;
    uint8_t bcc_calculated = 0U;
    uint8_t card_answered;
    uint8_t uid_changed;
    uint8_t new_tap_event;
    uint8_t uid_index;
    reader_auth_result_t auth_result;
    loan_result_t loan_result;
    uint8_t loan_persist_dirty = 0U;
    uint8_t loan_record_count;
    uint8_t debt_record_count;
    uint8_t reserve_record_count;
    uint8_t book_status_record_count;
    uint8_t reservation_changed;
    uint8_t key_pressed;
    uint8_t admin_now;
    char debt_clear_id[LOAN_READER_ID_LEN];
    char reserve_cancel_reader[LOAN_READER_ID_LEN];
    char reserve_cancel_book[LOAN_BOOK_ID_LEN];
    char book_admin_id[LOAN_BOOK_ID_LEN];
    uint8_t book_admin_event;
    char followup_book_id[LOAN_BOOK_ID_LEN];
    uint8_t followup_action;
    uint16_t followup_days;
    loan_audit_record_t audit_snapshot[LOAN_AUDIT_MAX_ENTRIES];
    uint8_t audit_count;
    uint8_t audit_index;
    uint8_t canceled_status;
    uint8_t reserve_print_index;
    uint8_t book_print_index;
    char event_time_text[24];
    char due_time_text[24];

    serial_command_poll();
    mqtt_app_poll();

    now_tick = HAL_GetTick();
    now_epoch = rtc_clock_now();

    {
      uint8_t net_online = mqtt_app_is_connected();

      if (net_online != last_net_online)
      {
        last_net_online = net_online;
        lcd_show_string(20, 80, 200, 16, 16,
                        (net_online != 0U) ? "NET:ONLINE " : "NET:OFFLINE",
                        (net_online != 0U) ? GREEN : RED);
        printf("[%lu ms] LCD_NET_STATUS=%s\r\n",
               (unsigned long)now_tick,
               (net_online != 0U) ? "ONLINE" : "OFFLINE");
      }
    }

    key_pressed = board_key_scan(now_tick);
    if (key_pressed != BOARD_KEY_CODE_NONE)
    {
      (void)snprintf(key_test_line,
                      sizeof(key_test_line),
                      "KEY:PRESS=%s       ",
                      board_key_name(key_pressed));
      lcd_show_string(20, 290, 220, 16, 16, key_test_line, MAGENTA);
      printf("[%lu ms] BOARD_KEY_PRESSED key=%s code=%u\r\n",
             (unsigned long)now_tick,
             board_key_name(key_pressed),
             (unsigned int)key_pressed);
    }

    /*
     * 管理员菜单打开期间屏蔽检索界面的 KEY1 激活，否则在管理员菜单里按 KEY1
     * 移动光标时会被检索页抢走按键（V12.4 板测发现的冲突，V12.5 修复）。
     */
    if (search_ui_task((admin_was_active != 0U) ? BOARD_KEY_CODE_NONE
                                                : key_pressed) != 0U)
    {
      search_was_active = 1U;
      HAL_Delay(10U);
      continue;
    }
    if (search_was_active != 0U)
    {
      /* 检索界面刚退出：恢复主界面静态文字（与管理员菜单退出同一套）。 */
      search_was_active = 0U;
      admin_ui_restore_home();
    }

    admin_now = admin_ui_task(key_pressed, now_tick, now_epoch);
    admin_was_active = admin_now;
    if (admin_now != 0U)
    {
      HAL_Delay(10U);
      continue;
    }

    if (serial_take_debt_clear_request(debt_clear_id, sizeof(debt_clear_id)) != 0U)
    {
      if (loan_service_clear_debt(debt_clear_id, now_epoch) != 0U)
      {
        loan_record_count =
            loan_service_export_records(loan_snapshot, LOAN_MAX_RECORDS);
        debt_record_count =
            loan_service_export_debts(debt_snapshot, LOAN_DEBT_MAX_READERS);
        reserve_record_count =
            loan_service_export_reservations(reserve_snapshot,
                                             LOAN_RESERVE_MAX_ENTRIES);
        book_status_record_count =
            loan_service_export_book_status(book_status_snapshot,
                                             LOAN_BOOK_STATUS_MAX_ENTRIES);

        if (loan_storage_save_all(loan_snapshot,
                                  loan_record_count,
                                  debt_snapshot,
                                  debt_record_count,
                                  reserve_snapshot,
                                  reserve_record_count,
                                  book_status_snapshot,
                                  book_status_record_count) != 0U)
        {
          printf("[%lu ms] FLASH_DEBT_CLEAR_OK reader=%s debt_count=%u reserve_count=%u\r\n",
                 (unsigned long)now_tick,
                 debt_clear_id,
                 (unsigned int)debt_record_count,
                 (unsigned int)reserve_record_count);
        }
        else
        {
          printf("[%lu ms] FLASH_DEBT_CLEAR_FAIL reader=%s\r\n",
                 (unsigned long)now_tick,
                 debt_clear_id);
        }
      }
      else
      {
        printf("[%lu ms] FINE_CLEAR_FAIL reader=%s\r\n",
               (unsigned long)now_tick,
               debt_clear_id);
      }
    }

    if (serial_take_reserve_cancel_request(
            reserve_cancel_reader,
            sizeof(reserve_cancel_reader),
            reserve_cancel_book,
            sizeof(reserve_cancel_book)) != 0U)
    {
      canceled_status = 0U;

      if (loan_service_cancel_reservation(reserve_cancel_reader,
                                          reserve_cancel_book,
                                          now_epoch,
                                          &canceled_status) != 0U)
      {
        loan_record_count =
            loan_service_export_records(loan_snapshot, LOAN_MAX_RECORDS);
        debt_record_count =
            loan_service_export_debts(debt_snapshot, LOAN_DEBT_MAX_READERS);
        reserve_record_count =
            loan_service_export_reservations(reserve_snapshot,
                                             LOAN_RESERVE_MAX_ENTRIES);
        book_status_record_count =
            loan_service_export_book_status(book_status_snapshot,
                                             LOAN_BOOK_STATUS_MAX_ENTRIES);

        if (loan_storage_save_all(loan_snapshot,
                                  loan_record_count,
                                  debt_snapshot,
                                  debt_record_count,
                                  reserve_snapshot,
                                  reserve_record_count,
                                  book_status_snapshot,
                                  book_status_record_count) != 0U)
        {
          printf("[%lu ms] RESERVE_CANCEL_OK reader=%s book=%s old_status=%u reserve_count=%u\r\n",
                 (unsigned long)now_tick,
                 reserve_cancel_reader,
                 reserve_cancel_book,
                 (unsigned int)canceled_status,
                 (unsigned int)reserve_record_count);
        }
        else
        {
          printf("[%lu ms] RESERVE_CANCEL_FLASH_FAIL reader=%s book=%s\r\n",
                 (unsigned long)now_tick,
                 reserve_cancel_reader,
                 reserve_cancel_book);
        }
      }
      else
      {
        printf("[%lu ms] RESERVE_CANCEL_NOT_FOUND reader=%s book=%s\r\n",
               (unsigned long)now_tick,
               reserve_cancel_reader,
               reserve_cancel_book);
      }
    }

    if (serial_take_reserve_list_request() != 0U)
    {
      reserve_record_count =
          loan_service_export_reservations(reserve_snapshot,
                                           LOAN_RESERVE_MAX_ENTRIES);
      printf("RESERVE_LIST_BEGIN count=%u\r\n",
             (unsigned int)reserve_record_count);

      for (reserve_print_index = 0U;
           reserve_print_index < reserve_record_count;
           reserve_print_index++)
      {
        const char *status_text = "UNKNOWN";

        if (reserve_snapshot[reserve_print_index].status ==
            LOAN_RESERVE_STATUS_QUEUED)
        {
          status_text = "QUEUED";
        }
        else if (reserve_snapshot[reserve_print_index].status ==
                 LOAN_RESERVE_STATUS_HELD)
        {
          status_text = "HELD";
        }

        printf("RESERVE_ITEM slot=%u book=%s reader=%s status=%s "
               "request_epoch=%lu hold_epoch=%lu expire_epoch=%lu\r\n",
               (unsigned int)reserve_print_index,
               reserve_snapshot[reserve_print_index].book_id,
               reserve_snapshot[reserve_print_index].reader_id,
               status_text,
               (unsigned long)reserve_snapshot[reserve_print_index].request_epoch,
               (unsigned long)reserve_snapshot[reserve_print_index].hold_epoch,
               (unsigned long)reserve_snapshot[reserve_print_index].expire_epoch);
      }

      printf("RESERVE_LIST_END\r\n");
    }

    if (serial_take_book_admin_request(book_admin_id,
                                       sizeof(book_admin_id),
                                       &book_admin_event) != 0U)
    {
      loan_result = loan_service_admin_change_book_state(
          book_admin_id, book_admin_event, now_tick, now_epoch);

      if (loan_result.code == LOAN_RESULT_BOOK_STATE_CHANGED)
      {
        loan_record_count =
            loan_service_export_records(loan_snapshot, LOAN_MAX_RECORDS);
        debt_record_count =
            loan_service_export_debts(debt_snapshot, LOAN_DEBT_MAX_READERS);
        reserve_record_count =
            loan_service_export_reservations(reserve_snapshot,
                                             LOAN_RESERVE_MAX_ENTRIES);
        book_status_record_count =
            loan_service_export_book_status(book_status_snapshot,
                                             LOAN_BOOK_STATUS_MAX_ENTRIES);

        if (loan_storage_save_all(loan_snapshot,
                                  loan_record_count,
                                  debt_snapshot,
                                  debt_record_count,
                                  reserve_snapshot,
                                  reserve_record_count,
                                  book_status_snapshot,
                                  book_status_record_count) != 0U)
        {
          printf("[%lu ms] BOOK_STATUS_OK book=%s old=%s new=%s "
                 "overdue_days=%u fine_x10=%lu compensation_x10=%lu "
                 "debt_x10=%lu canceled_reservations=%u book_state_count=%u "
                 "prior_payout_x10=%lu recovery_mark=%s refund_auto=0\r\n",
                 (unsigned long)now_tick,
                 loan_result.book_id,
                 book_state_text(loan_result.old_book_state),
                 book_state_text(loan_result.new_book_state),
                 (unsigned int)loan_result.overdue_days,
                 (unsigned long)loan_result.fine_x10,
                 (unsigned long)loan_result.compensation_x10,
                 (unsigned long)loan_result.debt_x10,
                 (unsigned int)loan_result.canceled_reservation_count,
                 (unsigned int)book_status_record_count,
                 (unsigned long)loan_result.prior_payout_x10,
                 (loan_result.recovery_mark != 0U) ? "COMPENSATED_REVIEW"
                                                   : "NONE");

          if (loan_result.canceled_reservation_count != 0U)
          {
            const char *cancel_reason =
                (book_admin_event == LOAN_BOOK_EVENT_SCRAP)
                    ? "ITEM_WITHDRAWN"
                    : ((book_admin_event == LOAN_BOOK_EVENT_DAMAGE)
                           ? "ITEM_DAMAGED"
                           : "ITEM_LOST");
            uint8_t cancel_index;

            for (cancel_index = 0U;
                 cancel_index < loan_service_get_last_cancel_count();
                 cancel_index++)
            {
              printf("BOOK_RESERVE_CANCELLED book=%s reader=%s "
                     "old_status=%u reason=%s\r\n",
                     loan_result.book_id,
                     loan_service_get_last_cancel_reader(cancel_index),
                     (unsigned int)loan_service_get_last_cancel_status(
                         cancel_index),
                     cancel_reason);
            }
          }
        }
        else
        {
          printf("[%lu ms] BOOK_STATUS_FLASH_FAIL book=%s\r\n",
                 (unsigned long)now_tick, book_admin_id);
        }
      }
      else if (loan_result.code == LOAN_RESULT_BOOK_HAS_RESERVATION)
      {
        printf("[%lu ms] BOOK_STATUS_DENIED code=HAS_RESERVATION book=%s "
               "state=%s\r\n",
               (unsigned long)now_tick,
               book_admin_id,
               book_state_text(loan_result.old_book_state));
      }
      else if (loan_result.code == LOAN_RESULT_BOOK_STATE_INVALID)
      {
        loan_record_count =
            loan_service_export_records(loan_snapshot, LOAN_MAX_RECORDS);
        debt_record_count =
            loan_service_export_debts(debt_snapshot, LOAN_DEBT_MAX_READERS);
        reserve_record_count =
            loan_service_export_reservations(reserve_snapshot,
                                             LOAN_RESERVE_MAX_ENTRIES);
        book_status_record_count =
            loan_service_export_book_status(book_status_snapshot,
                                             LOAN_BOOK_STATUS_MAX_ENTRIES);

        if (loan_storage_save_all(loan_snapshot,
                                  loan_record_count,
                                  debt_snapshot,
                                  debt_record_count,
                                  reserve_snapshot,
                                  reserve_record_count,
                                  book_status_snapshot,
                                  book_status_record_count) != 0U)
        {
          printf("[%lu ms] BOOK_STATUS_DENIED code=INVALID_TRANSITION book=%s "
                 "state=%s event=%u audit_saved=1\r\n",
                 (unsigned long)now_tick,
                 book_admin_id,
                 book_state_text(loan_result.old_book_state),
                 (unsigned int)book_admin_event);
        }
        else
        {
          printf("[%lu ms] BOOK_STATUS_DENIED code=INVALID_TRANSITION book=%s "
                 "state=%s event=%u audit_saved=0 flash_fail=1\r\n",
                 (unsigned long)now_tick,
                 book_admin_id,
                 book_state_text(loan_result.old_book_state),
                 (unsigned int)book_admin_event);
        }
      }
      else
      {
        printf("[%lu ms] BOOK_STATUS_FAIL code=%d book=%s\r\n",
               (unsigned long)now_tick,
               (int)loan_result.code,
               book_admin_id);
      }
    }

    if (serial_take_audit_list_request() != 0U)
    {
      audit_count = loan_service_export_audits(audit_snapshot,
                                                LOAN_AUDIT_MAX_ENTRIES);
      printf("AUDIT_LIST_BEGIN count=%u max=%u\r\n",
             (unsigned int)audit_count,
             (unsigned int)LOAN_AUDIT_MAX_ENTRIES);
      for (audit_index = 0U; audit_index < audit_count; audit_index++)
      {
        printf("AUDIT_ITEM seq=%lu time=%lu type=%s action=%u result=%u "
               "amount_x10=%lu book=%s reader=%s extra=%u\r\n",
               (unsigned long)audit_snapshot[audit_index].seq,
               (unsigned long)audit_snapshot[audit_index].epoch,
               audit_type_text(audit_snapshot[audit_index].audit_type),
               (unsigned int)audit_snapshot[audit_index].action_code,
               (unsigned int)audit_snapshot[audit_index].result_code,
               (unsigned long)audit_snapshot[audit_index].amount_x10,
               audit_snapshot[audit_index].book_id,
               audit_snapshot[audit_index].reader_id,
               (unsigned int)audit_snapshot[audit_index].extra);
      }
      printf("AUDIT_LIST_END\r\n");

      loan_service_record_audit_query(now_epoch, audit_count);
      loan_record_count =
          loan_service_export_records(loan_snapshot, LOAN_MAX_RECORDS);
      debt_record_count =
          loan_service_export_debts(debt_snapshot, LOAN_DEBT_MAX_READERS);
      reserve_record_count =
          loan_service_export_reservations(reserve_snapshot,
                                           LOAN_RESERVE_MAX_ENTRIES);
      book_status_record_count =
          loan_service_export_book_status(book_status_snapshot,
                                           LOAN_BOOK_STATUS_MAX_ENTRIES);
      if (loan_storage_save_all(loan_snapshot,
                                loan_record_count,
                                debt_snapshot,
                                debt_record_count,
                                reserve_snapshot,
                                reserve_record_count,
                                book_status_snapshot,
                                book_status_record_count) != 0U)
      {
        printf("AUDIT_QUERY_SAVED\r\n");
      }
      else
      {
        printf("AUDIT_QUERY_SAVE_FAIL\r\n");
      }
    }

    if (serial_take_followup_request(followup_book_id,
                                     sizeof(followup_book_id),
                                     &followup_action,
                                     &followup_days) != 0U)
    {
      loan_result = loan_service_update_overdue_followup(
          followup_book_id, followup_action, followup_days, now_epoch);

      if (loan_result.code == LOAN_RESULT_FOLLOWUP_UPDATED)
      {
        loan_record_count =
            loan_service_export_records(loan_snapshot, LOAN_MAX_RECORDS);
        debt_record_count =
            loan_service_export_debts(debt_snapshot, LOAN_DEBT_MAX_READERS);
        reserve_record_count =
            loan_service_export_reservations(reserve_snapshot,
                                             LOAN_RESERVE_MAX_ENTRIES);
        book_status_record_count =
            loan_service_export_book_status(book_status_snapshot,
                                             LOAN_BOOK_STATUS_MAX_ENTRIES);

        if (loan_storage_save_all(loan_snapshot,
                                  loan_record_count,
                                  debt_snapshot,
                                  debt_record_count,
                                  reserve_snapshot,
                                  reserve_record_count,
                                  book_status_snapshot,
                                  book_status_record_count) != 0U)
        {
          printf("[%lu ms] FOLLOWUP_OK book=%s reader=%s overdue_days=%u "
                 "state=%s promised_epoch=%lu next_epoch=%lu "
                 "FLASH_SAVE_OK count=%u\r\n",
                 (unsigned long)now_tick,
                 loan_result.book_id,
                 loan_result.reader_id,
                 (unsigned int)loan_result.overdue_days,
                 followup_state_text(loan_result.followup_state),
                 (unsigned long)loan_result.promised_return_epoch,
                 (unsigned long)loan_result.next_followup_epoch,
                 (unsigned int)loan_record_count);
        }
        else
        {
          printf("[%lu ms] FOLLOWUP_FLASH_FAIL book=%s\r\n",
                 (unsigned long)now_tick, followup_book_id);
        }
      }
      else
      {
        printf("[%lu ms] FOLLOWUP_FAIL code=%d book=%s overdue_days=%u\r\n",
               (unsigned long)now_tick,
               (int)loan_result.code,
               followup_book_id,
               (unsigned int)loan_result.overdue_days);
      }
    }

    if (serial_take_book_list_request() != 0U)
    {
      uint8_t known_book_count = loan_service_get_known_book_count();

      book_status_record_count =
          loan_service_export_book_status(book_status_snapshot,
                                           LOAN_BOOK_STATUS_MAX_ENTRIES);
      printf("BOOK_LIST_BEGIN count=%u archive_count=%u\r\n",
             (unsigned int)known_book_count,
             (unsigned int)book_status_record_count);

      for (book_print_index = 0U;
           book_print_index < known_book_count;
           book_print_index++)
      {
        const char *list_book_id =
            loan_service_get_known_book_id(book_print_index);
        uint8_t list_state = 0U;

        (void)loan_service_get_book_state_by_id(list_book_id, &list_state);
        printf("BOOK_ITEM slot=%u book=%s state=%s\r\n",
               (unsigned int)book_print_index,
               list_book_id,
               book_state_text(list_state));
      }

      printf("BOOK_LIST_END\r\n");
    }

    if (serial_take_lost_suspect_request() != 0U)
    {
      uint8_t suspect_count =
          loan_service_collect_lost_suspects(now_epoch,
                                             lost_suspects,
                                             LOAN_MAX_RECORDS);
      uint8_t suspect_index;

      printf("LOST_SUSPECT_BEGIN count=%u threshold_days=%u\r\n",
             (unsigned int)suspect_count,
             (unsigned int)LOAN_LOST_SUSPECT_DAYS);
      for (suspect_index = 0U;
           suspect_index < suspect_count;
           suspect_index++)
      {
        printf("LOST_SUSPECT_ITEM book=%s reader=%s overdue_days=%u "
               "due_epoch=%lu followup=%s contacts=%u last_epoch=%lu "
               "promised_epoch=%lu next_epoch=%lu "
               "action=REMIND_OR_CONFIRM_LOST\r\n",
               lost_suspects[suspect_index].book_id,
               lost_suspects[suspect_index].reader_id,
               (unsigned int)lost_suspects[suspect_index].overdue_days,
               (unsigned long)lost_suspects[suspect_index].due_epoch,
               followup_state_text(
                   lost_suspects[suspect_index].followup_state),
               (unsigned int)lost_suspects[suspect_index].contact_count,
               (unsigned long)lost_suspects[suspect_index].last_contact_epoch,
               (unsigned long)lost_suspects[suspect_index].promised_return_epoch,
               (unsigned long)lost_suspects[suspect_index].next_followup_epoch);
      }
      printf("LOST_SUSPECT_END\r\n");
    }

    if (now_epoch != last_rtc_lcd_second)
    {
      last_rtc_lcd_second = now_epoch;
      rtc_clock_format(rtc_time_line, sizeof(rtc_time_line), now_epoch);
      lcd_show_string(20, 230, 220, 16, 16, rtc_time_line, BLACK);

      reservation_changed = loan_service_refresh_reservations(now_epoch);
      if (reservation_changed != 0U)
      {
        loan_record_count =
            loan_service_export_records(loan_snapshot, LOAN_MAX_RECORDS);
        debt_record_count =
            loan_service_export_debts(debt_snapshot, LOAN_DEBT_MAX_READERS);
        reserve_record_count =
            loan_service_export_reservations(reserve_snapshot,
                                             LOAN_RESERVE_MAX_ENTRIES);
        book_status_record_count =
            loan_service_export_book_status(book_status_snapshot,
                                             LOAN_BOOK_STATUS_MAX_ENTRIES);

        if (loan_storage_save_all(loan_snapshot,
                                  loan_record_count,
                                  debt_snapshot,
                                  debt_record_count,
                                  reserve_snapshot,
                                  reserve_record_count,
                                  book_status_snapshot,
                                  book_status_record_count) != 0U)
        {
          printf("[%lu ms] RESERVE_AUTO_UPDATE changed=%u FLASH_SAVE_OK count=%u debt_count=%u reserve_count=%u\r\n",
                 (unsigned long)now_tick,
                 (unsigned int)reservation_changed,
                 (unsigned int)loan_record_count,
                 (unsigned int)debt_record_count,
                 (unsigned int)reserve_record_count);
        }
        else
        {
          printf("[%lu ms] RESERVE_AUTO_UPDATE changed=%u FLASH_SAVE_FAIL\r\n",
                 (unsigned long)now_tick,
                 (unsigned int)reservation_changed);
        }
      }
    }

    /* LED 心跳改为非阻塞，避免 HAL_Delay(1000) 把刷卡轮询限制到 1 秒一次。 */
    if ((now_tick - last_led_tick) >= 500U)
    {
      last_led_tick = now_tick;
      led_state = (uint8_t)(led_state ^ 0x01U);
      HAL_GPIO_WritePin(LED0_GPIO_Port,
                        LED0_Pin,
                        (led_state != 0U) ? GPIO_PIN_RESET : GPIO_PIN_SET);
    }

    /* 约每 150 ms 寻卡一次，给换卡和卡片掉电复位留出响应时间。 */
    if ((now_tick - last_poll_tick) < 150U)
    {
      continue;
    }
    last_poll_tick = now_tick;

    version_divider++;
    if (version_divider >= 50U)
    {
      version_divider = 0U;
      rc522_version = rc522_read_version();
      (void)snprintf(rc522_line, sizeof(rc522_line), "RC522 VER:0x%02X", rc522_version);
      lcd_show_string(20, 110, 220, 16, 16, rc522_line, BLACK);
    }

    /* WUPA 同时兼容 IDLE 状态的新卡和后续可能进入 HALT 的卡；当前固定使用实测较稳的 0x48 增益。 */
    rc522_diag_request(RC522_PICC_WUPA, 0x48U, &diag);
    card_answered = (uint8_t)(((diag.irq & 0x20U) != 0U) && (diag.fifo_count >= 2U));

    if (card_answered != 0U)
    {
      bcc_received = 0U;
      bcc_calculated = 0U;
      anti_result = rc522_diag_anticollision(rc522_uid,
                                             &bcc_received,
                                             &bcc_calculated,
                                             &anti_diag);
    }
    else
    {
      anti_result = RC522_NO_CARD;
    }

    if (anti_result == RC522_OK)
    {
      no_card_count = 0U;
      anti_fail_count = 0U;
      card_live = 1U;

      uid_changed = (uint8_t)(has_display_uid == 0U);
      for (uid_index = 0U; uid_index < 4U; uid_index++)
      {
        if (last_uid[uid_index] != rc522_uid[uid_index])
        {
          uid_changed = 1U;
        }
      }

      /*
       * 同一张卡移开后再次贴卡时 UID 数值不变，因此不能只靠 UID 变化判断新刷卡。
       * 一轮无应答会话结束并完成 RC522 恢复后重新武装 tap_armed。
       */
      new_tap_event = (uint8_t)((tap_armed != 0U) || (uid_changed != 0U));

      if (new_tap_event != 0U)
      {
        tap_armed = 0U;
        for (uid_index = 0U; uid_index < 4U; uid_index++)
        {
          last_uid[uid_index] = rc522_uid[uid_index];
        }
        has_display_uid = 1U;
        uid_event_count++;
        ui_state = 1U;

        (void)snprintf(rc522_uid_line,
                       sizeof(rc522_uid_line),
                       "UID: %02X %02X %02X %02X",
                       rc522_uid[0], rc522_uid[1], rc522_uid[2], rc522_uid[3]);
        lcd_show_string(20, 130, 220, 16, 16, rc522_uid_line, BLUE);

        (void)snprintf(rc522_status_line,
                       sizeof(rc522_status_line),
                       "CNT:%03lu STATE:OK  ",
                       (unsigned long)uid_event_count);
        lcd_show_string(20, 150, 220, 16, 16, rc522_status_line, DARKBLUE);

        printf("[%lu ms] RC522 UID=%02X %02X %02X %02X\r\n",
               (unsigned long)HAL_GetTick(),
               rc522_uid[0], rc522_uid[1], rc522_uid[2], rc522_uid[3]);

        auth_result = reader_authenticate(rc522_uid);
        if (auth_result.status == READER_AUTH_OK)
        {
          const char *role_code =
              (auth_result.role == READER_ROLE_TEACHER) ? "T" : "S";
          char user_label[20];
          uint8_t reader_limit =
              (auth_result.role == READER_ROLE_TEACHER)
                  ? LOAN_TEACHER_MAX_COUNT
                  : LOAN_STUDENT_MAX_COUNT;
          uint16_t loan_days =
              (auth_result.role == READER_ROLE_TEACHER)
                  ? LOAN_TEACHER_LOAN_DAYS
                  : LOAN_STUDENT_LOAN_DAYS;

          borrow_session = 1U;
          current_reader_type =
              (auth_result.role == READER_ROLE_TEACHER)
                  ? LOAN_READER_TEACHER
                  : LOAN_READER_STUDENT;
          (void)strncpy(current_reader_id,
                        auth_result.reader_id,
                        sizeof(current_reader_id) - 1U);
          current_reader_id[sizeof(current_reader_id) - 1U] = '\0';

          (void)snprintf(user_label, sizeof(user_label), "%s/%s",
                         role_code, auth_result.reader_id);
          (void)snprintf(rc522_auth_line,
                         sizeof(rc522_auth_line),
                         "USER:%-17s",
                         user_label);
          lcd_show_string(20, 170, 220, 16, 16, rc522_auth_line, GREEN);

          (void)snprintf(rc522_action_line,
                         sizeof(rc522_action_line),
                         "ACT:%-23s",
                         "SCAN BOOK");
          lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, GREEN);

          (void)snprintf(rc522_info_line,
                         sizeof(rc522_info_line),
                         "INFO:%-22s",
                         "READER SESSION");
          lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, DARKBLUE);

          printf("[%lu ms] READER_READY reader_id=%s name=%s role=%s limit=%u days=%u\r\n",
                 (unsigned long)HAL_GetTick(),
                 auth_result.reader_id,
                 auth_result.reader_name,
                 (auth_result.role == READER_ROLE_TEACHER) ? "TEACHER" : "STUDENT",
                 (unsigned int)reader_limit,
                 (unsigned int)loan_days);
        }
        else if (loan_service_is_book_uid(rc522_uid) != 0U)
        {
          if ((borrow_session != 0U) && (current_reader_id[0] != '\0'))
          {
            loan_result = loan_service_borrow(rc522_uid,
                                              current_reader_id,
                                              current_reader_type,
                                              now_tick,
                                              now_epoch);

            /* 读者刷到本人已借图书时，把“重复借阅”入口转成续借二次确认。 */
            if ((loan_result.code == LOAN_RESULT_ALREADY_LOANED) &&
                (strncmp(loan_result.owner_id,
                         current_reader_id,
                         LOAN_READER_ID_LEN) == 0))
            {
              loan_result = loan_service_request_renew(rc522_uid,
                                                       current_reader_id,
                                                       now_tick,
                                                       now_epoch);
            }
            else if (loan_result.code == LOAN_RESULT_ALREADY_LOANED)
            {
              loan_result = loan_service_request_reserve(rc522_uid,
                                                         current_reader_id,
                                                         now_tick,
                                                         now_epoch);
            }
          }
          else
          {
            loan_result = loan_service_return_book(rc522_uid,
                                                   now_tick,
                                                   now_epoch);
          }

          (void)snprintf(rc522_auth_line,
                         sizeof(rc522_auth_line),
                         "BOOK:%-17s",
                         loan_result.book_id);
          lcd_show_string(20, 170, 220, 16, 16, rc522_auth_line, BLUE);

          lcd_fill(20, 246, 239, 288, WHITE);

          if (loan_result.code == LOAN_RESULT_BORROW_OK)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "BORROW OK");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, GREEN);

            if (loan_result.reservation_consumed != 0U)
            {
              (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                             "INFO:RESERVE PICKUP");
            }
            else
            {
              (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                             "INFO:OWNER:%-16s", loan_result.owner_id);
            }
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, GREEN);

            rtc_clock_format(event_time_text,
                             sizeof(event_time_text),
                             loan_result.borrow_epoch);
            (void)snprintf(loan_time_line, sizeof(loan_time_line),
                           "B:%-19s", event_time_text);
            lcd_show_string(20, 250, 220, 16, 16, loan_time_line, GREEN);

            rtc_clock_format(due_time_text,
                             sizeof(due_time_text),
                             loan_result.due_epoch);
            (void)snprintf(loan_extra_line,
                           sizeof(loan_extra_line),
                           "DUE:%-19s",
                           due_time_text);
            lcd_show_string(20, 270, 220, 16, 16, loan_extra_line, GREEN);

            printf("[%lu ms] LOAN_BORROW_OK book=%s reader=%s tick=%lu time=%s due=%s reserve_pickup=%u\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.reader_id,
                   (unsigned long)loan_result.borrow_tick,
                   event_time_text,
                   due_time_text,
                   (unsigned int)loan_result.reservation_consumed);
            {
              char mqtt_fields[176];
              char reader_tag[17];
              hmac_crypto_reader_tag(loan_result.reader_id, reader_tag);
              (void)snprintf(mqtt_fields, sizeof(mqtt_fields),
                             "\"book\":\"%s\",\"rid\":\"%s\",\"time\":\"%s\",\"due\":\"%s\",\"reserve_pickup\":%u",
                             loan_result.book_id,
                             reader_tag,
                             event_time_text,
                             due_time_text,
                             (unsigned int)loan_result.reservation_consumed);
              (void)mqtt_app_publish_event("BORROW", mqtt_fields);
            }
            loan_persist_dirty = 1U;

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_RETURN_OK)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "RETURN OK");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, GREEN);

            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:WAS:%-18s", loan_result.owner_id);
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, GREEN);

            rtc_clock_format(event_time_text,
                             sizeof(event_time_text),
                             loan_result.borrow_epoch);
            (void)snprintf(loan_time_line, sizeof(loan_time_line),
                           "WAS:%-18s", event_time_text);
            lcd_show_string(20, 250, 220, 16, 16, loan_time_line, GREEN);

            rtc_clock_format(due_time_text,
                             sizeof(due_time_text),
                             loan_result.due_epoch);
            if (loan_result.overdue_days > 0U)
            {
                (void)snprintf(loan_extra_line,
                               sizeof(loan_extra_line),
                               "LATE:%uD F:%lu.%lu D:%lu.%lu",
                               (unsigned int)loan_result.overdue_days,
                               (unsigned long)(loan_result.fine_x10 / 10U),
                               (unsigned long)(loan_result.fine_x10 % 10U),
                               (unsigned long)(loan_result.debt_x10 / 10U),
                               (unsigned long)(loan_result.debt_x10 % 10U));
                lcd_show_string(20, 270, 220, 16, 16, loan_extra_line, RED);
            }
            else if (loan_result.debt_x10 > 0U)
            {
                (void)snprintf(loan_extra_line,
                               sizeof(loan_extra_line),
                               "DEBT:%lu.%lu YUAN",
                               (unsigned long)(loan_result.debt_x10 / 10U),
                               (unsigned long)(loan_result.debt_x10 % 10U));
                lcd_show_string(20, 270, 220, 16, 16, loan_extra_line, RED);
            }
            else
            {
                (void)snprintf(loan_extra_line,
                               sizeof(loan_extra_line),
                               "ON TIME");
                lcd_show_string(20, 270, 220, 16, 16, loan_extra_line, GREEN);
            }

            printf("[%lu ms] LOAN_RETURN_OK book=%s owner=%s borrow_tick=%lu borrow_time=%s due=%s overdue_days=%u fine_x10=%lu debt_x10=%lu\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.owner_id,
                   (unsigned long)loan_result.borrow_tick,
                   event_time_text,
                   due_time_text,
                   (unsigned int)loan_result.overdue_days,
                   (unsigned long)loan_result.fine_x10,
                   (unsigned long)loan_result.debt_x10);
            {
              char mqtt_fields[192];
              char reader_tag[17];
              hmac_crypto_reader_tag(loan_result.owner_id, reader_tag);
              (void)snprintf(mqtt_fields, sizeof(mqtt_fields),
                             "\"book\":\"%s\",\"rid\":\"%s\",\"borrow_time\":\"%s\",\"due\":\"%s\",\"overdue_days\":%u,\"fine_x10\":%lu,\"debt_x10\":%lu",
                             loan_result.book_id,
                             reader_tag,
                             event_time_text,
                             due_time_text,
                             (unsigned int)loan_result.overdue_days,
                             (unsigned long)loan_result.fine_x10,
                             (unsigned long)loan_result.debt_x10);
              (void)mqtt_app_publish_event("RETURN", mqtt_fields);
            }

            if ((loan_result.reservation_status ==
                 LOAN_RESERVE_STATUS_HELD) &&
                (loan_result.hold_expire_epoch != 0U))
            {
              lcd_fill(20, 210, 239, 226, WHITE);
              (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                             "INFO:HOLD:%-12s",
                             loan_result.reserve_reader_id);
              lcd_show_string(20, 210, 220, 16, 16,
                              rc522_info_line, BLUE);

              rtc_clock_format(due_time_text,
                               sizeof(due_time_text),
                               loan_result.hold_expire_epoch);
              (void)snprintf(loan_extra_line, sizeof(loan_extra_line),
                             "UNTIL %-19s", due_time_text);
              lcd_show_string(20, 270, 220, 16, 16,
                              loan_extra_line, BLUE);

              printf("[%lu ms] RESERVE_HELD book=%s reader=%s hold_epoch=%lu expire=%s\r\n",
                     (unsigned long)now_tick,
                     loan_result.book_id,
                     loan_result.reserve_reader_id,
                     (unsigned long)loan_result.hold_epoch,
                     due_time_text);
            }

            loan_persist_dirty = 1U;

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_RENEW_CONFIRM_REQUIRED)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "CONFIRM RENEW");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, BLUE);

            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:%-22s", "TAP SAME BOOK");
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, BLUE);

            rtc_clock_format(due_time_text,
                             sizeof(due_time_text),
                             loan_result.due_epoch);
            (void)snprintf(loan_time_line, sizeof(loan_time_line),
                           "DUE:%-19s", due_time_text);
            lcd_show_string(20, 250, 220, 16, 16, loan_time_line, BLUE);
            lcd_show_string(20, 270, 220, 16, 16, "AGAIN IN 30S", DARKBLUE);

            printf("[%lu ms] LOAN_RENEW_CONFIRM book=%s reader=%s due=%s renew_count=%u\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.reader_id,
                   due_time_text,
                   (unsigned int)loan_result.renew_count);
          }
          else if (loan_result.code == LOAN_RESULT_RENEW_OK)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "RENEW OK");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, GREEN);

            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:OWNER:%-16s", loan_result.owner_id);
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, GREEN);

            rtc_clock_format(event_time_text,
                             sizeof(event_time_text),
                             loan_result.previous_due_epoch);
            (void)snprintf(loan_time_line, sizeof(loan_time_line),
                           "OLD:%-19s", event_time_text);
            lcd_show_string(20, 250, 220, 16, 16, loan_time_line, DARKBLUE);

            rtc_clock_format(due_time_text,
                             sizeof(due_time_text),
                             loan_result.due_epoch);
            (void)snprintf(loan_extra_line, sizeof(loan_extra_line),
                           "NEW:%-19s", due_time_text);
            lcd_show_string(20, 270, 220, 16, 16, loan_extra_line, GREEN);

            printf("[%lu ms] LOAN_RENEW_OK book=%s reader=%s old_due=%s new_due=%s extend_days=%u renew_count=%u\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.reader_id,
                   event_time_text,
                   due_time_text,
                   (unsigned int)LOAN_RENEW_EXTEND_DAYS,
                   (unsigned int)loan_result.renew_count);
            loan_persist_dirty = 1U;

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_RENEW_LIMIT)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "RENEW LIMIT");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, RED);

            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:%-22s", "ONLY RENEW ONCE");
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, RED);
            lcd_show_string(20, 250, 220, 16, 16, "ALREADY RENEWED", RED);

            rtc_clock_format(due_time_text,
                             sizeof(due_time_text),
                             loan_result.due_epoch);
            (void)snprintf(loan_extra_line, sizeof(loan_extra_line),
                           "DUE:%-19s", due_time_text);
            lcd_show_string(20, 270, 220, 16, 16, loan_extra_line, RED);

            printf("[%lu ms] LOAN_RENEW_DENIED code=LIMIT book=%s reader=%s renew_count=%u\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.reader_id,
                   (unsigned int)loan_result.renew_count);

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_RENEW_OVERDUE)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "RENEW DENIED");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, RED);

            lcd_fill(20, 210, 239, 226, WHITE);
            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:OVERDUE:%uD",
                           (unsigned int)loan_result.overdue_days);
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, RED);

            (void)snprintf(loan_time_line, sizeof(loan_time_line),
                           "FINE:%lu.%lu YUAN",
                           (unsigned long)(loan_result.fine_x10 / 10U),
                           (unsigned long)(loan_result.fine_x10 % 10U));
            lcd_show_string(20, 250, 220, 16, 16, loan_time_line, RED);
            lcd_show_string(20, 270, 220, 16, 16, "RETURN FIRST", RED);

            printf("[%lu ms] LOAN_RENEW_DENIED code=OVERDUE book=%s reader=%s overdue_days=%u fine_x10=%lu\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.reader_id,
                   (unsigned int)loan_result.overdue_days,
                   (unsigned long)loan_result.fine_x10);

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_RENEW_DEBT)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "RENEW DENIED");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, RED);

            lcd_fill(20, 210, 239, 226, WHITE);
            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:DEBT:%lu.%lu YUAN",
                           (unsigned long)(loan_result.debt_x10 / 10U),
                           (unsigned long)(loan_result.debt_x10 % 10U));
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, RED);
            lcd_show_string(20, 250, 220, 16, 16, "DEBT OVER LIMIT", RED);
            lcd_show_string(20, 270, 220, 16, 16, "CLEAR DEBT FIRST", RED);

            printf("[%lu ms] LOAN_RENEW_DENIED code=DEBT book=%s reader=%s debt_x10=%lu block_x10=%u\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.reader_id,
                   (unsigned long)loan_result.debt_x10,
                   (unsigned int)LOAN_DEBT_BLOCK_X10);

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_RENEW_RESERVED)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "RENEW BLOCKED");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, RED);

            lcd_fill(20, 210, 239, 226, WHITE);
            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:RESERVED:%-11s",
                           loan_result.reserve_reader_id);
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, RED);

            rtc_clock_format(due_time_text,
                             sizeof(due_time_text),
                             loan_result.due_epoch);
            (void)snprintf(loan_time_line, sizeof(loan_time_line),
                           "DUE:%-19s", due_time_text);
            lcd_show_string(20, 250, 220, 16, 16, loan_time_line, RED);
            lcd_show_string(20, 270, 220, 16, 16, "RETURN REQUIRED", RED);

            printf("[%lu ms] LOAN_RENEW_DENIED code=RESERVED book=%s reader=%s reserve_reader=%s due=%s\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.reader_id,
                   loan_result.reserve_reader_id,
                   due_time_text);

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_RESERVE_CONFIRM_REQUIRED)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "CONFIRM RESERVE");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, BLUE);

            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:QUEUE POS:%u",
                           (unsigned int)loan_result.queue_position);
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, BLUE);
            lcd_show_string(20, 250, 220, 16, 16, "TAP SAME BOOK", BLUE);
            lcd_show_string(20, 270, 220, 16, 16, "AGAIN IN 30S", DARKBLUE);

            printf("[%lu ms] RESERVE_CONFIRM book=%s reader=%s queue_position=%u\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.reader_id,
                   (unsigned int)loan_result.queue_position);
          }
          else if (loan_result.code == LOAN_RESULT_RESERVE_QUEUED)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "RESERVE QUEUED");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, GREEN);

            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:QUEUE POS:%u",
                           (unsigned int)loan_result.queue_position);
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, GREEN);
            lcd_show_string(20, 250, 220, 16, 16, "HOLD 48H AFTER", DARKBLUE);
            lcd_show_string(20, 270, 220, 16, 16, "BOOK RETURN", DARKBLUE);

            printf("[%lu ms] RESERVE_QUEUED book=%s reader=%s queue_position=%u request_epoch=%lu\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.reader_id,
                   (unsigned int)loan_result.queue_position,
                   (unsigned long)loan_result.reserve_request_epoch);
            loan_persist_dirty = 1U;

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_RESERVE_DUPLICATE)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "ALREADY QUEUED");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, BLUE);

            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:QUEUE POS:%u",
                           (unsigned int)loan_result.queue_position);
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, BLUE);
            lcd_show_string(20, 250, 220, 16, 16, "WAIT FOR RETURN", DARKBLUE);
            lcd_show_string(20, 270, 220, 16, 16, "DO NOT REPEAT", DARKBLUE);

            printf("[%lu ms] RESERVE_DUPLICATE book=%s reader=%s queue_position=%u\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.reader_id,
                   (unsigned int)loan_result.queue_position);

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_RESERVE_HELD)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "BOOK HELD");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, BLUE);

            lcd_fill(20, 210, 239, 226, WHITE);
            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:HOLD:%-12s",
                           loan_result.reserve_reader_id);
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, BLUE);

            if (loan_result.hold_expire_epoch != 0U)
            {
              rtc_clock_format(due_time_text,
                               sizeof(due_time_text),
                               loan_result.hold_expire_epoch);
              (void)snprintf(loan_extra_line, sizeof(loan_extra_line),
                             "UNTIL %-19s", due_time_text);
              lcd_show_string(20, 270, 220, 16, 16,
                              loan_extra_line, BLUE);
            }
            else
            {
              lcd_show_string(20, 270, 220, 16, 16, "PICKUP SOON", BLUE);
            }

            printf("[%lu ms] RESERVE_HELD_DENIED book=%s reader=%s hold_reader=%s expire_epoch=%lu\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.reader_id,
                   loan_result.reserve_reader_id,
                   (unsigned long)loan_result.hold_expire_epoch);

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_BOOK_STATE_BLOCKED)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "BOOK UNAVAILABLE");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, RED);
            lcd_fill(20, 210, 239, 270, WHITE);
            (void)snprintf(loan_time_line, sizeof(loan_time_line),
                           "STATE:%s",
                           book_state_text(loan_result.new_book_state));
            lcd_show_string(20, 210, 220, 16, 16, loan_time_line, RED);

            printf("[%lu ms] BOOK_STATE_DENIED book=%s reader=%s state=%s\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.reader_id,
                   book_state_text(loan_result.new_book_state));

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_RESERVE_DENIED)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "RESERVE FULL");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, RED);
            lcd_show_string(20, 210, 220, 16, 16,
                            "INFO:QUEUE TABLE FULL", RED);
            lcd_show_string(20, 250, 220, 16, 16, "TRY LATER", RED);

            printf("[%lu ms] RESERVE_DENIED code=TABLE_FULL book=%s reader=%s\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.reader_id);

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_ALREADY_LOANED)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "BOOK ON LOAN");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, RED);

            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:OWNER:%-16s", loan_result.owner_id);
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, RED);

            printf("[%lu ms] LOAN_DENIED code=ALREADY_LOANED book=%s owner=%s\r\n",
                   (unsigned long)now_tick,
                   loan_result.book_id,
                   loan_result.owner_id);

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_NOT_LOANED)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "NOT BORROWED");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, RED);

            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:%-22s", "NO ACTIVE LOAN");
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, DARKBLUE);

            printf("[%lu ms] LOAN_REJECT code=NOT_LOANED book=%s\r\n",
                   (unsigned long)now_tick, loan_result.book_id);
          }
          else if (loan_result.code == LOAN_RESULT_READER_REQUIRED)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "SCAN READER FIRST");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, RED);

            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:%-22s", "BOOK IS AVAILABLE");
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, DARKBLUE);

            printf("[%lu ms] LOAN_REJECT code=READER_REQUIRED book=%s\r\n",
                   (unsigned long)now_tick, loan_result.book_id);
          }
          else if (loan_result.code == LOAN_RESULT_QUOTA_EXCEEDED)
          {
            uint8_t reader_limit =
                (current_reader_type == LOAN_READER_TEACHER)
                    ? LOAN_TEACHER_MAX_COUNT
                    : LOAN_STUDENT_MAX_COUNT;
            char action_text[24];

            (void)snprintf(action_text, sizeof(action_text),
                           "LIMIT %u BOOKS",
                           (unsigned int)reader_limit);
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", action_text);
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, RED);

            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:%-22s", "RETURN FIRST");
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, RED);

            (void)snprintf(loan_extra_line, sizeof(loan_extra_line),
                           "QUOTA:%u REACHED",
                           (unsigned int)reader_limit);
            lcd_show_string(20, 270, 220, 16, 16, loan_extra_line, RED);

            printf("[%lu ms] LOAN_DENIED code=QUOTA_EXCEEDED reader=%s type=%s limit=%u\r\n",
                   (unsigned long)now_tick,
                   loan_result.reader_id,
                   (current_reader_type == LOAN_READER_TEACHER) ? "TEACHER" : "STUDENT",
                   (unsigned int)reader_limit);

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_READER_OVERDUE)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "READER OVERDUE");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, RED);

            /* 该行旧内容可能更长；先填白整行，避免短字符串尾部残留上一帧字符。 */
            lcd_fill(20, 210, 239, 226, WHITE);
            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:FINE:%lu.%lu YUAN",
                           (unsigned long)(loan_result.fine_x10 / 10U),
                           (unsigned long)(loan_result.fine_x10 % 10U));
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, RED);

            rtc_clock_format(due_time_text,
                             sizeof(due_time_text),
                             loan_result.due_epoch);
            (void)snprintf(loan_extra_line, sizeof(loan_extra_line),
                           "LATE:%uD FINE:%lu.%lu",
                           (unsigned int)loan_result.overdue_days,
                           (unsigned long)(loan_result.fine_x10 / 10U),
                           (unsigned long)(loan_result.fine_x10 % 10U));
            lcd_show_string(20, 270, 220, 16, 16, loan_extra_line, RED);

            printf("[%lu ms] LOAN_DENIED code=READER_OVERDUE reader=%s owner=%s due=%s overdue_days=%u fine_x10=%lu\r\n",
                   (unsigned long)now_tick,
                   loan_result.reader_id,
                   loan_result.owner_id,
                   due_time_text,
                   (unsigned int)loan_result.overdue_days,
                   (unsigned long)loan_result.fine_x10);
            {
              char mqtt_fields[176];
              char reader_tag[17];
              char owner_tag[17];
              hmac_crypto_reader_tag(loan_result.reader_id, reader_tag);
              hmac_crypto_reader_tag(loan_result.owner_id, owner_tag);
              (void)snprintf(mqtt_fields, sizeof(mqtt_fields),
                             "\"rid\":\"%s\",\"owner_rid\":\"%s\",\"due\":\"%s\",\"overdue_days\":%u,\"fine_x10\":%lu",
                             reader_tag,
                             owner_tag,
                             due_time_text,
                             (unsigned int)loan_result.overdue_days,
                             (unsigned long)loan_result.fine_x10);
              (void)mqtt_app_publish_event("OVERDUE_ALERT", mqtt_fields);
            }

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_READER_DEBT)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "READER DEBT BLOCK");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, RED);

            lcd_fill(20, 210, 239, 226, WHITE);
            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:DEBT:%lu.%lu YUAN",
                           (unsigned long)(loan_result.debt_x10 / 10U),
                           (unsigned long)(loan_result.debt_x10 % 10U));
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, RED);

            (void)snprintf(loan_extra_line, sizeof(loan_extra_line),
                           "LIMIT 5.0 YUAN");
            lcd_show_string(20, 270, 220, 16, 16, loan_extra_line, RED);

            printf("[%lu ms] LOAN_DENIED code=READER_DEBT reader=%s debt_x10=%lu block_x10=%u\r\n",
                   (unsigned long)now_tick,
                   loan_result.reader_id,
                   (unsigned long)loan_result.debt_x10,
                   (unsigned int)LOAN_DEBT_BLOCK_X10);

            borrow_session = 0U;
            current_reader_id[0] = '\0';
            current_reader_type = LOAN_READER_STUDENT;
          }
          else if (loan_result.code == LOAN_RESULT_RF_GUARD)
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "REMOVE CARD");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, DARKBLUE);

            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:%-22s", "RF RETRY GUARD");
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, DARKBLUE);

            printf("[%lu ms] LOAN_GUARD code=RF_RETRY book=%s\r\n",
                   (unsigned long)now_tick, loan_result.book_id);
          }
          else
          {
            (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                           "ACT:%-23s", "LOAN STORE FULL");
            lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, RED);

            (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                           "INFO:%-22s", "RAM RECORD FULL");
            lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, RED);

            printf("[%lu ms] LOAN_REJECT code=%d book=%s\r\n",
                   (unsigned long)now_tick,
                   (int)loan_result.code,
                   loan_result.book_id);
          }

          /* 声光执行机构（任务书“执行机构”）：PB8 蜂鸣器按借还结果给出提示音。 */
          if ((loan_result.code == LOAN_RESULT_BORROW_OK) ||
              (loan_result.code == LOAN_RESULT_RETURN_OK) ||
              (loan_result.code == LOAN_RESULT_RENEW_OK) ||
              (loan_result.code == LOAN_RESULT_RESERVE_QUEUED) ||
              (loan_result.code == LOAN_RESULT_RESERVE_HELD))
          {
            if ((loan_result.overdue_days > 0U) || (loan_result.fine_x10 > 0U) ||
                (loan_result.debt_x10 > 0U) ||
                (loan_result.compensation_x10 > 0U))
            {
              beep_warn();
            }
            else
            {
              beep_ok();
            }
          }
          else if ((loan_result.code != LOAN_RESULT_NONE) &&
                   (loan_result.code != LOAN_RESULT_RENEW_CONFIRM_REQUIRED) &&
                   (loan_result.code != LOAN_RESULT_RESERVE_CONFIRM_REQUIRED) &&
                   (loan_result.code != LOAN_RESULT_RF_GUARD))
          {
            beep_reject();
          }

          /* 每次刷卡业务结果追加一行到 TF 卡 LIBLOG.TXT；卡未挂载时安全跳过。 */
          sd_log_loan_result(now_epoch, &loan_result);

          if (loan_persist_dirty != 0U)
          {
            loan_record_count =
                loan_service_export_records(loan_snapshot, LOAN_MAX_RECORDS);
            debt_record_count =
                loan_service_export_debts(debt_snapshot,
                                          LOAN_DEBT_MAX_READERS);
            reserve_record_count =
                loan_service_export_reservations(reserve_snapshot,
                                                 LOAN_RESERVE_MAX_ENTRIES);
            book_status_record_count =
                loan_service_export_book_status(book_status_snapshot,
                                                 LOAN_BOOK_STATUS_MAX_ENTRIES);
            if (loan_storage_save_all(loan_snapshot,
                                      loan_record_count,
                                      debt_snapshot,
                                      debt_record_count,
                                      reserve_snapshot,
                                      reserve_record_count,
                                      book_status_snapshot,
                                      book_status_record_count) != 0U)
            {
              printf("[%lu ms] FLASH_SAVE_OK count=%u debt_count=%u reserve_count=%u\r\n",
                     (unsigned long)now_tick,
                     (unsigned int)loan_record_count,
                     (unsigned int)debt_record_count,
                     (unsigned int)reserve_record_count);
            }
            else
            {
              printf("[%lu ms] FLASH_SAVE_FAIL count=%u debt_count=%u reserve_count=%u\r\n",
                     (unsigned long)now_tick,
                     (unsigned int)loan_record_count,
                     (unsigned int)debt_record_count,
                     (unsigned int)reserve_record_count);
            }
          }
        }
        else
        {
          (void)snprintf(rc522_auth_line,
                         sizeof(rc522_auth_line),
                         "CARD:%-17s",
                         "UNREGISTERED");
          lcd_show_string(20, 170, 220, 16, 16, rc522_auth_line, RED);

          (void)snprintf(rc522_action_line, sizeof(rc522_action_line),
                         "ACT:%-23s", "UNKNOWN CARD");
          lcd_show_string(20, 190, 220, 16, 16, rc522_action_line, RED);

          (void)snprintf(rc522_info_line, sizeof(rc522_info_line),
                         "INFO:%-22s", "NO BUSINESS ACTION");
          lcd_show_string(20, 210, 220, 16, 16, rc522_info_line, RED);

          printf("[%lu ms] CARD_DENIED reason=UNKNOWN_UID\r\n",
                 (unsigned long)HAL_GetTick());
          beep_reject();
        }
      }
      else if (ui_state != 1U)
      {
        ui_state = 1U;
        (void)snprintf(rc522_status_line,
                       sizeof(rc522_status_line),
                       "CNT:%03lu STATE:OK  ",
                       (unsigned long)uid_event_count);
        lcd_show_string(20, 150, 220, 16, 16, rc522_status_line, DARKBLUE);
      }

      /*
       * 读到 UID 后不立即反复关断 RF 场。
       * 同一张卡停留时，连续防冲突和 RF 掉电复位可能让卡片/兼容模块进入不稳定状态；
       * 改为连续无应答或持续防冲突失败达到阈值后，再做一次受控 RF 会话恢复。
       */
    }
    else
    {
      if (card_answered != 0U)
      {
        /* 有 ATQA 说明射频场内可能仍有卡，可能只是防冲突时序未恢复；
           此时不累计完全无应答次数，也不清除屏幕上最后一次有效 UID。 */
        no_card_count = 0U;
        if (anti_fail_count < 60000U)
        {
          anti_fail_count++;
        }

        error_log_divider++;
        if (error_log_divider >= 10U)
        {
          error_log_divider = 0U;
          printf("[%lu ms] RC522 ANTI FAIL n=%u r=%u IRQ=%02X E=%02X F=%02X C=%02X COL=%02X D=",
                 (unsigned long)HAL_GetTick(),
                 (unsigned int)anti_fail_count,
                 (unsigned int)anti_result,
                 anti_diag.irq,
                 anti_diag.error,
                 anti_diag.fifo_level,
                 anti_diag.control,
                 anti_diag.coll);
          for (diag_index = 0U; diag_index < anti_diag.fifo_count; diag_index++)
          {
            printf("%02X ", anti_diag.fifo_data[diag_index]);
          }
          printf("\r\n");
        }

        /*
         * 连续约 3 秒“有 ATQA 但防冲突失败”时，硬复位并重新初始化 RC522。
         * 阈值来自当前 150 ms 轮询周期的演示恢复策略，不是芯片手册规定值。[参考值-非验收线]
         */
        if (anti_fail_count == 20U)
        {
          printf("[%lu ms] RC522 ANTI_FAIL_HARD_REINIT\r\n", (unsigned long)HAL_GetTick());
          rc522_init();
          hard_reset_count++;
          anti_fail_count = 0U;
          no_card_count = 0U;
          rc522_version = rc522_read_version();
          printf("[%lu ms] RC522 REINIT VER=0x%02X TX=0x%02X ASK=0x%02X RF=0x%02X\r\n",
                 (unsigned long)HAL_GetTick(),
                 rc522_version,
                 rc522_read_reg(RC522_TX_CONTROL_REG),
                 rc522_read_reg(RC522_TX_ASK_REG),
                 rc522_read_reg(RC522_RF_CFG_REG));
        }
      }
      else
      {
        /* 只有 WUPA/REQA 完全无应答才累计“无响应”轮次。 */
        anti_fail_count = 0U;
        if (no_card_count < 255U)
        {
          no_card_count++;
        }
      }

      /*
       * 连续约 1.2 秒无应答时只更新状态行，不清除最后 UID。
       * 当前尚未实现完整 SELECT/HALT，RF 复位后卡片短暂不应答不能等价为物理移卡；
       * 保留最后卡号可避免屏幕在“读卡成功”和“横线”之间快速闪烁。
       */
      if ((card_live != 0U) && (no_card_count == 8U))
      {
        card_live = 0U;
        tap_armed = 1U;
        ui_state = 2U;

        (void)snprintf(rc522_status_line,
                       sizeof(rc522_status_line),
                       "CNT:%03lu STATE:IDLE",
                       (unsigned long)uid_event_count);
        lcd_show_string(20, 150, 220, 16, 16, rc522_status_line, DARKBLUE);
        printf("[%lu ms] RC522 NO_RESPONSE_1_2S_HARD_REINIT\r\n",
               (unsigned long)HAL_GetTick());

        /*
         * 实测仅开关 TxControl 射频场后，兼容模块可能仍不恢复；
         * 这里拉低 RST 并重新写入全部寄存器，同时让射频场短暂消失以使无源卡掉电。
         */
        rc522_init();
        hard_reset_count++;
        no_card_count = 0U;
        rc522_version = rc522_read_version();
        printf("[%lu ms] RC522 REINIT VER=0x%02X TX=0x%02X ASK=0x%02X RF=0x%02X\r\n",
               (unsigned long)HAL_GetTick(),
               rc522_version,
               rc522_read_reg(RC522_TX_CONTROL_REG),
               rc522_read_reg(RC522_TX_ASK_REG),
               rc522_read_reg(RC522_RF_CFG_REG));
      }
    }

    /* 每秒输出一次最新一轮原始状态；即使没有 UID，也能判断程序是否仍在轮询及失败寄存器。 */
    if ((now_tick - last_diag_log_tick) >= 1000U)
    {
      last_diag_log_tick = now_tick;
      printf("[%lu ms] DBG ans=%u res=%u no=%u af=%u live=%u hr=%lu "
             "REQ(i=%02X e=%02X f=%u c=%02X col=%02X) "
             "ANT(i=%02X e=%02X f=%u c=%02X col=%02X bcc=%02X/%02X) "
             "UID=%02X %02X %02X %02X\r\n",
             (unsigned long)now_tick,
             (unsigned int)card_answered,
             (unsigned int)anti_result,
             (unsigned int)no_card_count,
             (unsigned int)anti_fail_count,
             (unsigned int)card_live,
             (unsigned long)hard_reset_count,
             diag.irq, diag.error, diag.fifo_count, diag.control, diag.coll,
             anti_diag.irq, anti_diag.error, anti_diag.fifo_count, anti_diag.control, anti_diag.coll,
             bcc_received, bcc_calculated,
             rc522_uid[0], rc522_uid[1], rc522_uid[2], rc522_uid[3]);
    }
  }
  /* USER CODE END 3 */
}

/**
  * @brief System Clock Configuration
  * @retval None
  */
void SystemClock_Config(void)
{
  RCC_OscInitTypeDef RCC_OscInitStruct = {0};
  RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

  /** Initializes the RCC Oscillators according to the specified parameters
  * in the RCC_OscInitTypeDef structure.
  */
  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSE;
  RCC_OscInitStruct.HSEState = RCC_HSE_ON;
  RCC_OscInitStruct.HSEPredivValue = RCC_HSE_PREDIV_DIV1;
  RCC_OscInitStruct.HSIState = RCC_HSI_ON;
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSE;
  RCC_OscInitStruct.PLL.PLLMUL = RCC_PLL_MUL9;
  if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
  {
    Error_Handler();
  }

  /** Initializes the CPU, AHB and APB buses clocks
  */
  RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK|RCC_CLOCKTYPE_SYSCLK
                              |RCC_CLOCKTYPE_PCLK1|RCC_CLOCKTYPE_PCLK2;
  RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
  RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
  RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV2;
  RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV1;

  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_2) != HAL_OK)
  {
    Error_Handler();
  }
}

/**
  * @brief USART1 Initialization Function
  * @param None
  * @retval None
  */
static void MX_USART1_UART_Init(void)
{

  /* USER CODE BEGIN USART1_Init 0 */

  /* USER CODE END USART1_Init 0 */

  /* USER CODE BEGIN USART1_Init 1 */

  /* USER CODE END USART1_Init 1 */
  huart1.Instance = USART1;
  huart1.Init.BaudRate = 115200;
  huart1.Init.WordLength = UART_WORDLENGTH_8B;
  huart1.Init.StopBits = UART_STOPBITS_1;
  huart1.Init.Parity = UART_PARITY_NONE;
  huart1.Init.Mode = UART_MODE_TX_RX;
  huart1.Init.HwFlowCtl = UART_HWCONTROL_NONE;
  huart1.Init.OverSampling = UART_OVERSAMPLING_16;
  if (HAL_UART_Init(&huart1) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN USART1_Init 2 */

  /* USER CODE END USART1_Init 2 */

}

/**
  * @brief GPIO Initialization Function
  * @param None
  * @retval None
  */
static void MX_GPIO_Init(void)
{
  GPIO_InitTypeDef GPIO_InitStruct = {0};
  /* USER CODE BEGIN MX_GPIO_Init_1 */

  /* USER CODE END MX_GPIO_Init_1 */

  /* GPIO Ports Clock Enable */
  __HAL_RCC_GPIOA_CLK_ENABLE();
  __HAL_RCC_GPIOB_CLK_ENABLE();

  /*Configure GPIO pin Output Level */
  HAL_GPIO_WritePin(LED0_GPIO_Port, LED0_Pin, GPIO_PIN_SET);

  /*Configure GPIO pin : LED0_Pin */
  GPIO_InitStruct.Pin = LED0_Pin;
  GPIO_InitStruct.Mode = GPIO_MODE_OUTPUT_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(LED0_GPIO_Port, &GPIO_InitStruct);

  /* USER CODE BEGIN MX_GPIO_Init_2 */

  /* USER CODE END MX_GPIO_Init_2 */
}

/* USER CODE BEGIN 4 */
/* 正点原子精英板：KEY0=PE4、KEY1=PE3 为低电平按下；WK_UP=PA0 为高电平按下。 */
#define BOARD_KEY0_PORT GPIOE
#define BOARD_KEY0_PIN GPIO_PIN_4
#define BOARD_KEY1_PORT GPIOE
#define BOARD_KEY1_PIN GPIO_PIN_3
#define BOARD_KEY_UP_PORT GPIOA
#define BOARD_KEY_UP_PIN GPIO_PIN_0
#define BOARD_KEY_DEBOUNCE_MS 20U

#define BOARD_KEY_MASK_UP 0x01U
#define BOARD_KEY_MASK_KEY1 0x02U
#define BOARD_KEY_MASK_KEY0 0x04U

static void board_keys_init(void)
{
  GPIO_InitTypeDef key_gpio = {0};

  __HAL_RCC_GPIOA_CLK_ENABLE();
  __HAL_RCC_GPIOE_CLK_ENABLE();

  key_gpio.Pin = BOARD_KEY0_PIN | BOARD_KEY1_PIN;
  key_gpio.Mode = GPIO_MODE_INPUT;
  key_gpio.Pull = GPIO_PULLUP;
  key_gpio.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(GPIOE, &key_gpio);

  key_gpio.Pin = BOARD_KEY_UP_PIN;
  key_gpio.Mode = GPIO_MODE_INPUT;
  key_gpio.Pull = GPIO_PULLDOWN;
  key_gpio.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(BOARD_KEY_UP_PORT, &key_gpio);
}

static uint8_t board_key_read_pressed_mask(void)
{
  uint8_t mask = 0U;

  if (HAL_GPIO_ReadPin(BOARD_KEY_UP_PORT, BOARD_KEY_UP_PIN) == GPIO_PIN_SET)
  {
    mask |= BOARD_KEY_MASK_UP;
  }
  if (HAL_GPIO_ReadPin(BOARD_KEY1_PORT, BOARD_KEY1_PIN) == GPIO_PIN_RESET)
  {
    mask |= BOARD_KEY_MASK_KEY1;
  }
  if (HAL_GPIO_ReadPin(BOARD_KEY0_PORT, BOARD_KEY0_PIN) == GPIO_PIN_RESET)
  {
    mask |= BOARD_KEY_MASK_KEY0;
  }

  return mask;
}

/* 返回 2=WK_UP、1=KEY1、0=KEY0 的一次“按下沿”；无有效按下事件时返回 0xFF。 */
static uint8_t board_key_scan(uint32_t now_ms)
{
  static uint8_t stable_mask = 0U;
  static uint8_t candidate_mask = 0U;
  static uint32_t candidate_tick = 0U;
  uint8_t raw_mask = board_key_read_pressed_mask();
  uint8_t newly_pressed;

  if (raw_mask != candidate_mask)
  {
    candidate_mask = raw_mask;
    candidate_tick = now_ms;
    return BOARD_KEY_CODE_NONE;
  }

  if ((now_ms - candidate_tick) < BOARD_KEY_DEBOUNCE_MS)
  {
    return BOARD_KEY_CODE_NONE;
  }

  if (candidate_mask == stable_mask)
  {
    return BOARD_KEY_CODE_NONE;
  }

  newly_pressed = (uint8_t)(candidate_mask & (uint8_t)(~stable_mask));
  stable_mask = candidate_mask;

  if ((newly_pressed & BOARD_KEY_MASK_UP) != 0U)
  {
    return BOARD_KEY_CODE_UP;
  }
  if ((newly_pressed & BOARD_KEY_MASK_KEY1) != 0U)
  {
    return BOARD_KEY_CODE_KEY1;
  }
  if ((newly_pressed & BOARD_KEY_MASK_KEY0) != 0U)
  {
    return BOARD_KEY_CODE_KEY0;
  }

  return BOARD_KEY_CODE_NONE;
}

static const char *board_key_name(uint8_t key_code)
{
  if (key_code == BOARD_KEY_CODE_UP)
  {
    return "UP";
  }
  if (key_code == BOARD_KEY_CODE_KEY1)
  {
    return "KEY1";
  }
  if (key_code == BOARD_KEY_CODE_KEY0)
  {
    return "KEY0";
  }
  return "NONE";
}

#define ADMIN_PAGE_MENU 0U
#define ADMIN_PAGE_LIST 1U
#define ADMIN_PAGE_CONFIRM 2U
#define ADMIN_PAGE_RESULT 3U
#define ADMIN_PAGE_ACTION 4U
#define ADMIN_PAGE_FOLLOWUP_RESULT 5U
#define ADMIN_PAGE_AUTH 6U
#define ADMIN_PAGE_BOOK_LIST 7U
#define ADMIN_PAGE_BOOK_ACTION 8U
#define ADMIN_PAGE_BOOK_CONFIRM 9U
#define ADMIN_PAGE_BOOK_RESULT 10U
#define ADMIN_LIST_VISIBLE 6U
#define ADMIN_ACTION_COUNT 7U
#define ADMIN_MENU_ITEM_COUNT 3U
#define ADMIN_BOOK_ACTION_COUNT 7U
#define ADMIN_BOOK_VISIBLE 6U

/*
 * 管理员进入鉴权（#41 / FR-H04 口令项）：
 * - 空闲按 KEY0 先进入 4 位 PIN 输入页，PIN 正确才显示管理员菜单；
 * - KEY1 当前位 0-9 循环，KEY0 确认当前位并前进（第 4 位确认后自动比对），
 *   WK_UP 退格，光标在第 1 位时按 WK_UP 取消并回主界面；
 * - 连续输错 3 次锁定 30 秒（锁定期间按键无效，到期自动清零重试）。
 */
#define ADMIN_PIN_LEN 4U
#define ADMIN_MAX_ATTEMPTS 3U
#define ADMIN_LOCKOUT_MS 30000U

static uint8_t admin_ui_save_all(void)
{
  static loan_persist_record_t admin_loans[LOAN_MAX_RECORDS];
  static loan_debt_record_t admin_debts[LOAN_DEBT_MAX_READERS];
  static loan_reserve_record_t admin_reserves[LOAN_RESERVE_MAX_ENTRIES];
  static loan_book_status_record_t admin_books[LOAN_BOOK_STATUS_MAX_ENTRIES];
  uint8_t loan_count;
  uint8_t debt_count;
  uint8_t reserve_count;
  uint8_t book_count;

  loan_count = loan_service_export_records(admin_loans, LOAN_MAX_RECORDS);
  debt_count = loan_service_export_debts(admin_debts, LOAN_DEBT_MAX_READERS);
  reserve_count = loan_service_export_reservations(admin_reserves,
                                                   LOAN_RESERVE_MAX_ENTRIES);
  book_count = loan_service_export_book_status(admin_books,
                                               LOAN_BOOK_STATUS_MAX_ENTRIES);

  return loan_storage_save_all(admin_loans,
                               loan_count,
                               admin_debts,
                               debt_count,
                               admin_reserves,
                               reserve_count,
                               admin_books,
                               book_count);
}

static void admin_ui_restore_home(void)
{
  lcd_fill(0, 126, 239, 319, WHITE);
  lcd_show_string(20, 130, 220, 16, 16, "UID: -- -- -- --  ", BLUE);
  lcd_show_string(20, 150, 220, 16, 16, "CNT:000 STATE:WAIT", DARKBLUE);
  lcd_show_string(20, 170, 220, 16, 16, "CARD:WAIT CARD", DARKBLUE);
  lcd_show_string(20, 190, 220, 16, 16, "ACT:WAIT READER", DARKBLUE);
  lcd_show_string(20, 210, 220, 16, 16, "INFO:ADMIN CLOSED", DARKBLUE);
  lcd_show_string(20, 250, 220, 16, 16, "LAST:--", DARKBLUE);
  lcd_show_string(20, 270, 220, 16, 16, "DUE:--", DARKBLUE);
  lcd_show_string(20, 290, 220, 16, 16, "K0:ADMIN K1:SEARCH", MAGENTA);
}

static void admin_ui_money(char *output, uint32_t capacity, uint32_t value_x10)
{
  if ((output == 0) || (capacity == 0U))
  {
    return;
  }

  (void)snprintf(output, capacity, "%lu.%lu",
                 (unsigned long)(value_x10 / 10U),
                 (unsigned long)(value_x10 % 10U));
}

static void admin_ui_render_list(const loan_lost_suspect_t *suspects,
                                 uint8_t suspect_count,
                                 uint8_t cursor)
{
  char line[40];
  uint8_t row_count = (uint8_t)(suspect_count + 1U);
  uint8_t scroll = 0U;
  uint8_t visible_index;
  uint8_t row_index;

  if (cursor >= ADMIN_LIST_VISIBLE)
  {
    scroll = (uint8_t)(cursor - ADMIN_LIST_VISIBLE + 1U);
  }

  lcd_fill(0, 104, 239, 319, WHITE);
  lcd_show_string(16, 112, 220, 16, 16, "LOST SUSPECT LIST", RED);
  (void)snprintf(line, sizeof(line), "N=%u OVERDUE>=60D",
                 (unsigned int)suspect_count);
  lcd_show_string(16, 132, 220, 16, 16, line, DARKBLUE);

  for (visible_index = 0U;
       visible_index < ADMIN_LIST_VISIBLE;
       visible_index++)
  {
    uint16_t row_y = (uint16_t)(150U + ((uint16_t)visible_index * 21U));

    row_index = (uint8_t)(scroll + visible_index);
    if (row_index >= row_count)
    {
      break;
    }

    if (row_index < suspect_count)
    {
      (void)snprintf(line, sizeof(line), "%s%s %s %uD",
                     (row_index == cursor) ? ">" : " ",
                     suspects[row_index].book_id,
                     suspects[row_index].reader_id,
                     (unsigned int)suspects[row_index].overdue_days);
    }
    else
    {
      (void)snprintf(line, sizeof(line), "%s[BACK]",
                     (row_index == cursor) ? ">" : " ");
    }

    lcd_show_string(16, row_y, 220, 16, 16, line,
                    (row_index == cursor) ? RED : BLACK);
  }

  lcd_show_string(16, 290, 220, 16, 16, "UP/K1 MOVE K0 OK", MAGENTA);
}

static void admin_ui_render_action(const loan_lost_suspect_t *suspect,
                                   uint8_t cursor)
{
  static const char *const action_labels[ADMIN_ACTION_COUNT] = {
      "REMIND",
      "PROMISE +3D",
      "PROMISE +7D",
      "PROMISE +15D",
      "UNREACHABLE",
      "CONFIRM LOST",
      "BACK"
  };
  char line[40];
  uint8_t index;

  lcd_fill(0, 104, 239, 319, WHITE);
  lcd_show_string(16, 110, 220, 16, 16, "READER FOLLOWUP", RED);

  (void)snprintf(line, sizeof(line), "%s %s %uD N:%u",
                 suspect->book_id,
                 suspect->reader_id,
                 (unsigned int)suspect->overdue_days,
                 (unsigned int)suspect->contact_count);
  lcd_show_string(16, 130, 220, 16, 16, line, DARKBLUE);

  for (index = 0U; index < ADMIN_ACTION_COUNT; index++)
  {
    uint16_t row_y = (uint16_t)(150U + ((uint16_t)index * 19U));
    uint16_t color;

    if (index == cursor)
    {
      color = RED;
    }
    else if (index == 5U)
    {
      color = MAGENTA;
    }
    else
    {
      color = BLACK;
    }

    (void)snprintf(line, sizeof(line), "%s%s",
                   (index == cursor) ? ">" : " ",
                   action_labels[index]);
    lcd_show_string(20, row_y, 210, 16, 16, line, color);
  }

  lcd_show_string(16, 290, 220, 16, 16, "UP/K1 MOVE K0 OK", MAGENTA);
}

static void admin_ui_render_lost_confirm(const loan_lost_suspect_t *suspect,
                                        uint8_t cursor)
{
  char line[40];

  lcd_fill(0, 104, 239, 319, WHITE);
  lcd_show_string(16, 112, 220, 16, 16, "CONFIRM LOST?", RED);
  (void)snprintf(line, sizeof(line), "BOOK:%s", suspect->book_id);
  lcd_show_string(16, 146, 220, 16, 16, line, BLACK);
  (void)snprintf(line, sizeof(line), "READER:%s", suspect->reader_id);
  lcd_show_string(16, 170, 220, 16, 16, line, DARKBLUE);
  (void)snprintf(line, sizeof(line), "OVERDUE:%u DAYS",
                 (unsigned int)suspect->overdue_days);
  lcd_show_string(16, 194, 220, 16, 16, line, DARKBLUE);

  if (cursor == 0U)
  {
    lcd_show_string(24, 230, 210, 16, 16, "> CONFIRM LOST", RED);
    lcd_show_string(24, 254, 210, 16, 16, "  CANCEL", DARKBLUE);
  }
  else
  {
    lcd_show_string(24, 230, 210, 16, 16, "  CONFIRM LOST", DARKBLUE);
    lcd_show_string(24, 254, 210, 16, 16, "> CANCEL", BLACK);
  }
  lcd_show_string(16, 290, 220, 16, 16, "K0 SELECT", MAGENTA);
}

static const char *admin_book_event_text(uint8_t event)
{
  switch (event)
  {
  case LOAN_BOOK_EVENT_LOST:
    return "LOST";
  case LOAN_BOOK_EVENT_DAMAGE:
    return "DAMAGE";
  case LOAN_BOOK_EVENT_DAMAGE_RETURN:
    return "DAMAGE_RETURN";
  case LOAN_BOOK_EVENT_REPAIR:
    return "REPAIR";
  case LOAN_BOOK_EVENT_SCRAP:
    return "SCRAP";
  case LOAN_BOOK_EVENT_RELIST:
    return "RELIST";
  case LOAN_BOOK_EVENT_FOUND:
    return "FOUND";
  default:
    return "UNKNOWN";
  }
}

/* 与 loan_service.c 的六态迁移表一致，仅用于菜单中把不可用动作置灰提示。 */
static uint8_t admin_book_event_allowed(uint8_t state, uint8_t event)
{
  switch (event)
  {
  case LOAN_BOOK_EVENT_LOST:
  case LOAN_BOOK_EVENT_DAMAGE:
    return ((state == LOAN_BOOK_STATE_AVAILABLE) ||
            (state == LOAN_BOOK_STATE_BORROWED) ||
            (state == LOAN_BOOK_STATE_HELD)) ? 1U : 0U;
  case LOAN_BOOK_EVENT_DAMAGE_RETURN:
    return (state == LOAN_BOOK_STATE_BORROWED) ? 1U : 0U;
  case LOAN_BOOK_EVENT_REPAIR:
  case LOAN_BOOK_EVENT_SCRAP:
    return (state == LOAN_BOOK_STATE_DAMAGED) ? 1U : 0U;
  case LOAN_BOOK_EVENT_RELIST:
    return (state == LOAN_BOOK_STATE_WITHDRAWN) ? 1U : 0U;
  case LOAN_BOOK_EVENT_FOUND:
    return (state == LOAN_BOOK_STATE_LOST) ? 1U : 0U;
  default:
    return 0U;
  }
}

static void admin_ui_render_menu(uint8_t cursor)
{
  static const char *const menu_labels[ADMIN_MENU_ITEM_COUNT] = {
      "LOST SUSPECTS", "BOOK EXCEPTIONS", "EXIT"};
  char line[40];
  uint8_t index;

  lcd_fill(0, 104, 239, 319, WHITE);
  lcd_show_string(16, 112, 220, 16, 16, "ADMIN MENU", RED);
  for (index = 0U; index < ADMIN_MENU_ITEM_COUNT; index++)
  {
    uint16_t row_y = (uint16_t)(148U + ((uint16_t)index * 30U));

    (void)snprintf(line, sizeof(line), "%s%s",
                   (index == cursor) ? "> " : "  ", menu_labels[index]);
    lcd_show_string(24, row_y, 210, 16, 16, line,
                    (index == cursor) ? RED : DARKBLUE);
  }
  lcd_show_string(16, 290, 220, 16, 16, "UP/K1 MOVE K0 OK", MAGENTA);
}

static void admin_ui_render_book_list(uint8_t cursor)
{
  char line[40];
  uint8_t total = book_catalog_count();
  uint8_t row_count = (uint8_t)(total + 1U);
  uint8_t scroll = 0U;
  uint8_t visible_index;
  uint8_t row_index;

  if (cursor >= ADMIN_BOOK_VISIBLE)
  {
    scroll = (uint8_t)(cursor - ADMIN_BOOK_VISIBLE + 1U);
  }

  lcd_fill(0, 104, 239, 319, WHITE);
  lcd_show_string(16, 108, 220, 16, 16, "BOOK EXCEPTIONS", RED);
  lcd_show_string(16, 126, 220, 16, 16, "SELECT BOOK", DARKBLUE);

  for (visible_index = 0U; visible_index < ADMIN_BOOK_VISIBLE; visible_index++)
  {
    uint16_t row_y = (uint16_t)(148U + ((uint16_t)visible_index * 21U));

    row_index = (uint8_t)(scroll + visible_index);
    if (row_index >= row_count)
    {
      break;
    }

    if (row_index < total)
    {
      const book_catalog_item_t *item = book_catalog_get(row_index);
      uint8_t state = 0U;

      if (item != 0)
      {
        (void)loan_service_get_book_state_by_id(item->book_id, &state);
        (void)snprintf(line, sizeof(line), "%s%s %s",
                       (row_index == cursor) ? ">" : " ",
                       item->book_id,
                       book_state_text(state));
      }
      else
      {
        (void)snprintf(line, sizeof(line), "%s--", (row_index == cursor) ? ">" : " ");
      }
    }
    else
    {
      (void)snprintf(line, sizeof(line), "%s[BACK]",
                     (row_index == cursor) ? ">" : " ");
    }

    lcd_show_string(16, row_y, 224, 16, 16, line,
                    (row_index == cursor) ? RED : BLACK);
  }

  lcd_show_string(16, 288, 220, 16, 16, "UP/K1 MOVE K0 OK", MAGENTA);
}

static void admin_ui_render_book_action(const char *book_id,
                                        uint8_t old_state,
                                        uint8_t cursor)
{
  static const char *const book_action_labels[ADMIN_BOOK_ACTION_COUNT] = {
      "DAMAGE", "DAMAGE RETURN", "SCRAP", "REPAIR", "FOUND", "RELIST", "BACK"};
  static const uint8_t book_action_events[ADMIN_BOOK_ACTION_COUNT] = {
      LOAN_BOOK_EVENT_DAMAGE, LOAN_BOOK_EVENT_DAMAGE_RETURN,
      LOAN_BOOK_EVENT_SCRAP, LOAN_BOOK_EVENT_REPAIR,
      LOAN_BOOK_EVENT_FOUND, LOAN_BOOK_EVENT_RELIST, 0U};
  char line[40];
  uint8_t index;

  lcd_fill(0, 104, 239, 319, WHITE);
  lcd_show_string(16, 108, 220, 16, 16, "BOOK ACTION", RED);
  (void)snprintf(line, sizeof(line), "BOOK:%s %s", book_id,
                 book_state_text(old_state));
  lcd_show_string(16, 126, 224, 16, 16, line, DARKBLUE);

  for (index = 0U; index < ADMIN_BOOK_ACTION_COUNT; index++)
  {
    uint16_t row_y = (uint16_t)(146U + ((uint16_t)index * 19U));
    uint16_t color;

    if (index == cursor)
    {
      color = RED;
    }
    else if ((index == (ADMIN_BOOK_ACTION_COUNT - 1U)) ||
             (admin_book_event_allowed(old_state,
                                       book_action_events[index]) != 0U))
    {
      color = BLACK;
    }
    else
    {
      color = DARKBLUE; /* 当前状态不可用，仍可选，由 service 复核并留审计 */
    }

    (void)snprintf(line, sizeof(line), "%s%s",
                   (index == cursor) ? ">" : " ", book_action_labels[index]);
    lcd_show_string(20, row_y, 214, 16, 16, line, color);
  }

  lcd_show_string(16, 288, 220, 16, 16, "UP/K1 MOVE K0 OK", MAGENTA);
}

static void admin_ui_render_book_confirm(const char *book_id,
                                         uint8_t old_state,
                                         uint8_t event,
                                         uint8_t cursor)
{
  char line[40];

  lcd_fill(0, 104, 239, 319, WHITE);
  lcd_show_string(16, 112, 220, 16, 16, "CONFIRM ACTION?", RED);
  (void)snprintf(line, sizeof(line), "BOOK:%s", book_id);
  lcd_show_string(16, 146, 220, 16, 16, line, BLACK);
  (void)snprintf(line, sizeof(line), "NOW:%s", book_state_text(old_state));
  lcd_show_string(16, 170, 220, 16, 16, line, DARKBLUE);
  (void)snprintf(line, sizeof(line), "DO:%s", admin_book_event_text(event));
  lcd_show_string(16, 194, 220, 16, 16, line, MAGENTA);

  if (cursor == 0U)
  {
    lcd_show_string(24, 236, 210, 16, 16, "> EXECUTE", RED);
    lcd_show_string(24, 260, 210, 16, 16, "  CANCEL", DARKBLUE);
  }
  else
  {
    lcd_show_string(24, 236, 210, 16, 16, "  EXECUTE", DARKBLUE);
    lcd_show_string(24, 260, 210, 16, 16, "> CANCEL", BLACK);
  }
  lcd_show_string(16, 290, 220, 16, 16, "K0 SELECT", MAGENTA);
}

static void admin_ui_render_book_result(const loan_result_t *result,
                                        uint8_t event,
                                        uint8_t save_ok,
                                        uint32_t debt_x10)
{
  char line[40];
  char fine_text[12];
  char compensation_text[12];
  char debt_text[12];

  lcd_fill(0, 104, 239, 319, WHITE);

  if ((result->code == LOAN_RESULT_BOOK_STATE_CHANGED) && (save_ok != 0U))
  {
    lcd_show_string(16, 108, 220, 16, 16, "BOOK STATE SAVED", RED);
    (void)snprintf(line, sizeof(line), "BOOK:%s", result->book_id);
    lcd_show_string(16, 138, 220, 16, 16, line, BLACK);
    (void)snprintf(line, sizeof(line), "%s -> %s",
                   book_state_text(result->old_book_state),
                   book_state_text(result->new_book_state));
    lcd_show_string(16, 160, 224, 16, 16, line, DARKBLUE);

    if ((event == LOAN_BOOK_EVENT_FOUND) && (result->recovery_mark != 0U))
    {
      admin_ui_money(fine_text, sizeof(fine_text), result->prior_payout_x10);
      (void)snprintf(line, sizeof(line), "PRIOR:%s REVIEW", fine_text);
      lcd_show_string(16, 184, 224, 16, 16, line, MAGENTA);
    }
    else
    {
      lcd_show_string(16, 184, 224, 16, 16, "NO PRIOR PAYOUT", DARKBLUE);
    }

    admin_ui_money(fine_text, sizeof(fine_text), result->fine_x10);
    admin_ui_money(compensation_text, sizeof(compensation_text),
                   result->compensation_x10);
    admin_ui_money(debt_text, sizeof(debt_text), debt_x10);
    (void)snprintf(line, sizeof(line), "FINE:%s COMP:%s",
                   fine_text, compensation_text);
    lcd_show_string(16, 208, 224, 16, 16, line, DARKBLUE);
    (void)snprintf(line, sizeof(line), "DEBT:%s CANCEL:%u",
                   debt_text,
                   (unsigned int)result->canceled_reservation_count);
    lcd_show_string(16, 232, 224, 16, 16, line, DARKBLUE);
    if (result->canceled_reservation_count != 0U)
    {
      lcd_show_string(16, 256, 224, 16, 16, "RESERVE NOTICE IN UART", BLACK);
    }
  }
  else if (result->code == LOAN_RESULT_BOOK_STATE_CHANGED)
  {
    lcd_show_string(16, 112, 220, 16, 16, "RAM OK FLASH FAIL", RED);
    (void)snprintf(line, sizeof(line), "BOOK:%s", result->book_id);
    lcd_show_string(16, 146, 220, 16, 16, line, BLACK);
    lcd_show_string(16, 174, 220, 16, 16, "CHECK COM6 LOG", DARKBLUE);
  }
  else if (result->code == LOAN_RESULT_BOOK_STATE_INVALID)
  {
    lcd_show_string(16, 112, 220, 16, 16, "ACTION DENIED", RED);
    (void)snprintf(line, sizeof(line), "BOOK:%s", result->book_id);
    lcd_show_string(16, 144, 220, 16, 16, line, BLACK);
    (void)snprintf(line, sizeof(line), "STATE:%s",
                   book_state_text(result->old_book_state));
    lcd_show_string(16, 166, 220, 16, 16, line, DARKBLUE);
    (void)snprintf(line, sizeof(line), "DO:%s", admin_book_event_text(event));
    lcd_show_string(16, 188, 220, 16, 16, line, DARKBLUE);
    lcd_show_string(16, 210, 220, 16, 16, (save_ok != 0U) ? "AUDIT SAVED"
                                                        : "AUDIT SAVE FAIL",
                    (save_ok != 0U) ? BLACK : RED);
  }
  else
  {
    lcd_show_string(16, 112, 220, 16, 16, "BOOK ACTION FAIL", RED);
    (void)snprintf(line, sizeof(line), "BOOK:%s", result->book_id);
    lcd_show_string(16, 146, 220, 16, 16, line, BLACK);
    (void)snprintf(line, sizeof(line), "CODE:%d STATE:%s",
                   (int)result->code,
                   book_state_text(result->old_book_state));
    lcd_show_string(16, 170, 224, 16, 16, line, DARKBLUE);
  }

  lcd_show_string(16, 290, 220, 16, 16, "K0 BACK TO LIST", MAGENTA);
}

static void admin_ui_render_auth(const uint8_t *digits,
                                 uint8_t pos,
                                 uint8_t fail_count,
                                 uint32_t lock_left_s)
{
  char pin_line[40];
  char status_line[40];
  uint8_t n = 0U;
  uint8_t index;

  lcd_fill(0, 104, 239, 319, WHITE);
  lcd_show_string(16, 112, 220, 16, 16, "ADMIN LOGIN", RED);

  n = (uint8_t)snprintf(pin_line, sizeof(pin_line), "PIN: ");
  for (index = 0U; index < ADMIN_PIN_LEN; index++)
  {
    if (index < pos)
    {
      pin_line[n++] = (char)('0' + digits[index]);
    }
    else if (index == pos)
    {
      pin_line[n++] = '[';
      pin_line[n++] = (char)('0' + digits[index]);
      pin_line[n++] = ']';
    }
    else
    {
      pin_line[n++] = '_';
    }
    pin_line[n++] = ' ';
  }
  pin_line[n] = '\0';
  lcd_show_string(16, 154, 230, 16, 16, pin_line, BLACK);

  if (lock_left_s > 0U)
  {
    (void)snprintf(status_line, sizeof(status_line), "LOCKED WAIT %luS",
                   (unsigned long)lock_left_s);
    lcd_show_string(16, 188, 224, 16, 16, status_line, RED);
  }
  else if (fail_count > 0U)
  {
    (void)snprintf(status_line, sizeof(status_line), "WRONG PIN %u/%u",
                   (unsigned int)fail_count,
                   (unsigned int)ADMIN_MAX_ATTEMPTS);
    lcd_show_string(16, 188, 224, 16, 16, status_line, RED);
  }
  else
  {
    lcd_show_string(16, 188, 224, 16, 16, "ENTER 4-DIGIT PIN", DARKBLUE);
  }

  lcd_show_string(16, 240, 224, 16, 16, "K1:0-9 K0:NEXT", MAGENTA);
  lcd_show_string(16, 264, 224, 16, 16, "UP:DEL(AT 1ST=EXIT)", MAGENTA);
  lcd_show_string(16, 294, 230, 16, 16, "ADMIN AREA - AUTH REQ", DARKBLUE);
}

static uint8_t admin_pin_matches(const uint8_t *digits)
{
  static const uint8_t s_admin_pin[ADMIN_PIN_LEN] = {2U, 0U, 2U, 6U}; /* "2026" */
  uint8_t diff = 0U;
  uint8_t index;

  for (index = 0U; index < ADMIN_PIN_LEN; index++)
  {
    diff = (uint8_t)(diff | (uint8_t)(digits[index] ^ s_admin_pin[index]));
  }
  return (diff == 0U) ? 1U : 0U;
}

/*
 * 管理员异常处理菜单。
 * 返回 1 表示菜单正在占用主循环，暂时不执行刷卡状态机；返回 0 表示已退出。
 * 赔偿、预约级联和 Flash 保存仍调用正式 service/storage API，UI 不复制业务规则。
 */
static uint8_t admin_ui_task(uint8_t key_code,
                             uint32_t now_ms,
                             uint32_t now_epoch)
{
  static uint8_t active = 0U;
  static uint8_t page = ADMIN_PAGE_MENU;
  static uint8_t cursor = 0U;
  static uint8_t suspect_count = 0U;
  static uint8_t selected_index = 0U;
  static uint8_t save_ok = 0U;
  static uint32_t current_debt_x10 = 0U;
  static char action_reader[LOAN_READER_ID_LEN];
  static loan_lost_suspect_t suspects[LOAN_MAX_RECORDS];
  static loan_result_t action_result;
  static loan_result_t book_result;
  static uint8_t selected_book_index = 0U;
  static uint8_t book_action_cursor = 0U;
  static uint8_t selected_event = 0U;
  static uint8_t auth_digits[ADMIN_PIN_LEN];
  static uint8_t auth_pos = 0U;
  static uint8_t auth_fail_count = 0U;
  static uint32_t auth_lock_until = 0U;

  char line[40];
  char fine_text[12];
  char compensation_text[12];
  char debt_text[12];
  uint8_t row_count;
  uint8_t index;

  if (active == 0U)
  {
    if (key_code != BOARD_KEY_CODE_KEY0)
    {
      return 0U;
    }

    active = 1U;
    page = ADMIN_PAGE_AUTH;
    cursor = 0U;
    suspect_count = 0U;
    auth_pos = 0U;
    for (index = 0U; index < ADMIN_PIN_LEN; index++)
    {
      auth_digits[index] = 0U;
    }
    printf("[%lu ms] ADMIN_LOGIN_BEGIN\r\n", (unsigned long)now_ms);
    admin_ui_render_auth(auth_digits, auth_pos,
                         (auth_lock_until != 0U) ? auth_fail_count : 0U,
                         (auth_lock_until != 0U)
                             ? (((auth_lock_until - now_ms) + 999U) / 1000U)
                             : 0U);
    return 1U;
  }

  if (page == ADMIN_PAGE_AUTH)
  {
    uint32_t lock_left_s = 0U;

    if (auth_lock_until != 0U)
    {
      if ((int32_t)(auth_lock_until - now_ms) > 0)
      {
        lock_left_s = ((auth_lock_until - now_ms) + 999U) / 1000U;
        if (key_code != BOARD_KEY_CODE_NONE)
        {
          admin_ui_render_auth(auth_digits, auth_pos, auth_fail_count, lock_left_s);
        }
        return 1U;
      }
      auth_lock_until = 0U;
      auth_fail_count = 0U;
      auth_pos = 0U;
      for (index = 0U; index < ADMIN_PIN_LEN; index++)
      {
        auth_digits[index] = 0U;
      }
      admin_ui_render_auth(auth_digits, auth_pos, 0U, 0U);
      if (key_code == BOARD_KEY_CODE_NONE)
      {
        return 1U;
      }
    }

    if (key_code == BOARD_KEY_CODE_NONE)
    {
      return 1U;
    }

    if (key_code == BOARD_KEY_CODE_KEY1)
    {
      auth_digits[auth_pos] = (uint8_t)((auth_digits[auth_pos] + 1U) % 10U);
      admin_ui_render_auth(auth_digits, auth_pos, auth_fail_count, 0U);
    }
    else if (key_code == BOARD_KEY_CODE_UP)
    {
      if (auth_pos > 0U)
      {
        auth_pos--;
        auth_digits[auth_pos] = 0U;
        admin_ui_render_auth(auth_digits, auth_pos, auth_fail_count, 0U);
      }
      else
      {
        printf("[%lu ms] ADMIN_LOGIN_CANCEL\r\n", (unsigned long)now_ms);
        active = 0U;
        admin_ui_restore_home();
        return 0U;
      }
    }
    else if (key_code == BOARD_KEY_CODE_KEY0)
    {
      auth_pos++;
      if (auth_pos < ADMIN_PIN_LEN)
      {
        auth_digits[auth_pos] = 0U;
        admin_ui_render_auth(auth_digits, auth_pos, auth_fail_count, 0U);
      }
      else if (admin_pin_matches(auth_digits) != 0U)
      {
        printf("[%lu ms] ADMIN_LOGIN_OK\r\n", (unsigned long)now_ms);
        auth_fail_count = 0U;
        auth_lock_until = 0U;
        page = ADMIN_PAGE_MENU;
        cursor = 0U;
        admin_ui_render_menu(cursor);
      }
      else
      {
        auth_fail_count++;
        printf("[%lu ms] ADMIN_LOGIN_FAIL attempts=%u\r\n",
               (unsigned long)now_ms,
               (unsigned int)auth_fail_count);
        auth_pos = 0U;
        for (index = 0U; index < ADMIN_PIN_LEN; index++)
        {
          auth_digits[index] = 0U;
        }
        if (auth_fail_count >= ADMIN_MAX_ATTEMPTS)
        {
          auth_lock_until = now_ms + ADMIN_LOCKOUT_MS;
          printf("[%lu ms] ADMIN_LOCKOUT ms=%lu attempts=%u\r\n",
                 (unsigned long)now_ms,
                 (unsigned long)ADMIN_LOCKOUT_MS,
                 (unsigned int)auth_fail_count);
          admin_ui_render_auth(auth_digits, auth_pos, auth_fail_count,
                               ADMIN_LOCKOUT_MS / 1000U);
        }
        else
        {
          admin_ui_render_auth(auth_digits, auth_pos, auth_fail_count, 0U);
        }
      }
    }
    return 1U;
  }

  if (key_code == BOARD_KEY_CODE_NONE)
  {
    return 1U;
  }

  if (page == ADMIN_PAGE_MENU)
  {
    if ((key_code == BOARD_KEY_CODE_UP) ||
        (key_code == BOARD_KEY_CODE_KEY1))
    {
      if (key_code == BOARD_KEY_CODE_UP)
      {
        cursor = (cursor == 0U) ? (uint8_t)(ADMIN_MENU_ITEM_COUNT - 1U)
                                : (uint8_t)(cursor - 1U);
      }
      else
      {
        cursor = (uint8_t)((cursor + 1U) % ADMIN_MENU_ITEM_COUNT);
      }
      admin_ui_render_menu(cursor);
    }
    else if (key_code == BOARD_KEY_CODE_KEY0)
    {
      if (cursor == 2U)
      {
        printf("[%lu ms] ADMIN_LOGOUT\r\n", (unsigned long)now_ms);
        active = 0U;
        admin_ui_restore_home();
        return 0U;
      }

      if (cursor == 1U)
      {
        cursor = 0U;
        page = ADMIN_PAGE_BOOK_LIST;
        admin_ui_render_book_list(cursor);
      }
      else
      {
        suspect_count = loan_service_collect_lost_suspects(
            now_epoch, suspects, LOAN_MAX_RECORDS);
        cursor = 0U;
        page = ADMIN_PAGE_LIST;
        admin_ui_render_list(suspects, suspect_count, cursor);
      }
    }
  }
  else if (page == ADMIN_PAGE_BOOK_LIST)
  {
    uint8_t total = book_catalog_count();
    row_count = (uint8_t)(total + 1U);

    if (key_code == BOARD_KEY_CODE_UP)
    {
      cursor = (cursor == 0U) ? (uint8_t)(row_count - 1U)
                              : (uint8_t)(cursor - 1U);
    }
    else if (key_code == BOARD_KEY_CODE_KEY1)
    {
      cursor = (uint8_t)((cursor + 1U) % row_count);
    }
    else if (key_code == BOARD_KEY_CODE_KEY0)
    {
      if (cursor >= total)
      {
        page = ADMIN_PAGE_MENU;
        cursor = 1U;
        admin_ui_render_menu(cursor);
        return 1U;
      }

      selected_book_index = cursor;
      book_action_cursor = (uint8_t)(ADMIN_BOOK_ACTION_COUNT - 1U);
      cursor = book_action_cursor;
      page = ADMIN_PAGE_BOOK_ACTION;
      {
        const book_catalog_item_t *item = book_catalog_get(selected_book_index);
        uint8_t old_state = 0U;

        if (item == 0)
        {
          page = ADMIN_PAGE_BOOK_LIST;
          cursor = 0U;
          admin_ui_render_book_list(cursor);
          return 1U;
        }
        (void)loan_service_get_book_state_by_id(item->book_id, &old_state);
        admin_ui_render_book_action(item->book_id, old_state, cursor);
      }
      return 1U;
    }

    admin_ui_render_book_list(cursor);
  }
  else if (page == ADMIN_PAGE_BOOK_ACTION)
  {
    if ((key_code == BOARD_KEY_CODE_UP) ||
        (key_code == BOARD_KEY_CODE_KEY1))
    {
      if (key_code == BOARD_KEY_CODE_UP)
      {
        cursor = (cursor == 0U) ? (uint8_t)(ADMIN_BOOK_ACTION_COUNT - 1U)
                                : (uint8_t)(cursor - 1U);
      }
      else
      {
        cursor = (uint8_t)((cursor + 1U) % ADMIN_BOOK_ACTION_COUNT);
      }
      book_action_cursor = cursor;
      {
        const book_catalog_item_t *item = book_catalog_get(selected_book_index);
        uint8_t old_state = 0U;

        if (item != 0)
        {
          (void)loan_service_get_book_state_by_id(item->book_id, &old_state);
          admin_ui_render_book_action(item->book_id, old_state, cursor);
        }
      }
    }
    else if (key_code == BOARD_KEY_CODE_KEY0)
    {
      static const uint8_t book_action_events[ADMIN_BOOK_ACTION_COUNT] = {
          LOAN_BOOK_EVENT_DAMAGE, LOAN_BOOK_EVENT_DAMAGE_RETURN,
          LOAN_BOOK_EVENT_SCRAP, LOAN_BOOK_EVENT_REPAIR,
          LOAN_BOOK_EVENT_FOUND, LOAN_BOOK_EVENT_RELIST, 0U};
      const book_catalog_item_t *item = book_catalog_get(selected_book_index);
      uint8_t old_state = 0U;

      if (item == 0)
      {
        page = ADMIN_PAGE_BOOK_LIST;
        cursor = 0U;
        admin_ui_render_book_list(cursor);
        return 1U;
      }

      if (cursor == (ADMIN_BOOK_ACTION_COUNT - 1U))
      {
        page = ADMIN_PAGE_BOOK_LIST;
        cursor = selected_book_index;
        admin_ui_render_book_list(cursor);
        return 1U;
      }

      book_action_cursor = cursor;
      selected_event = book_action_events[cursor];
      (void)loan_service_get_book_state_by_id(item->book_id, &old_state);
      cursor = 1U; /* 高风险：默认停在 CANCEL */
      page = ADMIN_PAGE_BOOK_CONFIRM;
      admin_ui_render_book_confirm(item->book_id, old_state, selected_event,
                                   cursor);
    }
  }
  else if (page == ADMIN_PAGE_BOOK_CONFIRM)
  {
    const book_catalog_item_t *item = book_catalog_get(selected_book_index);
    uint8_t old_state = 0U;

    if (item == 0)
    {
      page = ADMIN_PAGE_BOOK_LIST;
      cursor = 0U;
      admin_ui_render_book_list(cursor);
      return 1U;
    }

    if ((key_code == BOARD_KEY_CODE_UP) ||
        (key_code == BOARD_KEY_CODE_KEY1))
    {
      cursor = (uint8_t)(cursor ^ 0x01U);
      (void)loan_service_get_book_state_by_id(item->book_id, &old_state);
      admin_ui_render_book_confirm(item->book_id, old_state, selected_event,
                                   cursor);
    }
    else if (key_code == BOARD_KEY_CODE_KEY0)
    {
      if (cursor == 1U)
      {
        cursor = book_action_cursor;
        page = ADMIN_PAGE_BOOK_ACTION;
        (void)loan_service_get_book_state_by_id(item->book_id, &old_state);
        admin_ui_render_book_action(item->book_id, old_state, cursor);
        return 1U;
      }

      action_reader[0] = '\0';
      current_debt_x10 = 0U;
      save_ok = 0U;
      book_result = loan_service_admin_change_book_state(
          item->book_id, selected_event, now_ms, now_epoch);

      if (book_result.code == LOAN_RESULT_BOOK_STATE_CHANGED)
      {
        if ((book_result.owner_id[0] != '\0') &&
            (strcmp(book_result.owner_id, "--") != 0))
        {
          (void)strncpy(action_reader, book_result.owner_id,
                        sizeof(action_reader) - 1U);
          action_reader[sizeof(action_reader) - 1U] = '\0';
        }
        save_ok = admin_ui_save_all();
        if (action_reader[0] != '\0')
        {
          current_debt_x10 = loan_service_get_debt(action_reader);
        }

        printf("[%lu ms] ADMIN_UI_BOOK_OK book=%s event=%s old=%s new=%s "
               "reader=%s overdue_days=%u fine_x10=%lu compensation_x10=%lu "
               "debt_x10=%lu canceled_reservations=%u prior_payout_x10=%lu "
               "recovery_mark=%s refund_auto=0 flash_save=%u\r\n",
               (unsigned long)now_ms,
               book_result.book_id,
               admin_book_event_text(selected_event),
               book_state_text(book_result.old_book_state),
               book_state_text(book_result.new_book_state),
               (action_reader[0] != '\0') ? action_reader : "--",
               (unsigned int)book_result.overdue_days,
               (unsigned long)book_result.fine_x10,
               (unsigned long)book_result.compensation_x10,
               (unsigned long)current_debt_x10,
               (unsigned int)book_result.canceled_reservation_count,
               (unsigned long)book_result.prior_payout_x10,
               (book_result.recovery_mark != 0U) ? "COMPENSATED_REVIEW"
                                                 : "NONE",
               (unsigned int)save_ok);

        if (book_result.canceled_reservation_count != 0U)
        {
          const char *cancel_reason =
              (selected_event == LOAN_BOOK_EVENT_SCRAP)
                  ? "ITEM_WITHDRAWN"
                  : ((selected_event == LOAN_BOOK_EVENT_DAMAGE)
                         ? "ITEM_DAMAGED"
                         : "ITEM_LOST");
          uint8_t cancel_index;
          uint8_t cancel_total = loan_service_get_last_cancel_count();

          for (cancel_index = 0U;
               (cancel_index < book_result.canceled_reservation_count) &&
               (cancel_index < cancel_total);
               cancel_index++)
          {
            printf("BOOK_RESERVE_CANCELLED book=%s reader=%s old_status=%u "
                   "reason=%s\r\n",
                   book_result.book_id,
                   loan_service_get_last_cancel_reader(cancel_index),
                   (unsigned int)loan_service_get_last_cancel_status(
                       cancel_index),
                   cancel_reason);
          }
        }
      }
      else if (book_result.code == LOAN_RESULT_BOOK_STATE_INVALID)
      {
        /* service 已追加一条 INVALID_TRANSITION 审计记录，这里落盘审计。 */
        save_ok = admin_ui_save_all();
        printf("[%lu ms] ADMIN_UI_BOOK_DENIED book=%s event=%s "
               "code=INVALID_TRANSITION old=%s audit_saved=%u\r\n",
               (unsigned long)now_ms,
               book_result.book_id,
               admin_book_event_text(selected_event),
               book_state_text(book_result.old_book_state),
               (unsigned int)save_ok);
      }
      else
      {
        printf("[%lu ms] ADMIN_UI_BOOK_FAIL book=%s event=%s code=%d "
               "old=%s flash_save=0\r\n",
               (unsigned long)now_ms,
               book_result.book_id,
               admin_book_event_text(selected_event),
               (int)book_result.code,
               book_state_text(book_result.old_book_state));
      }

      page = ADMIN_PAGE_BOOK_RESULT;
      cursor = 0U;
      admin_ui_render_book_result(&book_result, selected_event,
                                  save_ok, current_debt_x10);
      return 1U;
    }
  }
  else if (page == ADMIN_PAGE_BOOK_RESULT)
  {
    if (key_code == BOARD_KEY_CODE_KEY0)
    {
      cursor = selected_book_index;
      page = ADMIN_PAGE_BOOK_LIST;
      admin_ui_render_book_list(cursor);
    }
  }
  else if (page == ADMIN_PAGE_LIST)
  {
    row_count = (uint8_t)(suspect_count + 1U);

    if (key_code == BOARD_KEY_CODE_UP)
    {
      cursor = (cursor == 0U) ? (uint8_t)(row_count - 1U)
                              : (uint8_t)(cursor - 1U);
    }
    else if (key_code == BOARD_KEY_CODE_KEY1)
    {
      cursor = (uint8_t)((cursor + 1U) % row_count);
    }
    else if (key_code == BOARD_KEY_CODE_KEY0)
    {
      if (cursor >= suspect_count)
      {
        page = ADMIN_PAGE_MENU;
        cursor = 0U;
        admin_ui_render_menu(cursor);
        return 1U;
      }

      selected_index = cursor;
      cursor = (uint8_t)(ADMIN_ACTION_COUNT - 1U);
      page = ADMIN_PAGE_ACTION;
      admin_ui_render_action(&suspects[selected_index], cursor);
      return 1U;
    }

    admin_ui_render_list(suspects, suspect_count, cursor);
  }
  else if (page == ADMIN_PAGE_ACTION)
  {
    if ((key_code == BOARD_KEY_CODE_UP) ||
        (key_code == BOARD_KEY_CODE_KEY1))
    {
      if (key_code == BOARD_KEY_CODE_UP)
      {
        cursor = (cursor == 0U) ? (uint8_t)(ADMIN_ACTION_COUNT - 1U)
                                : (uint8_t)(cursor - 1U);
      }
      else
      {
        cursor = (uint8_t)((cursor + 1U) % ADMIN_ACTION_COUNT);
      }
      admin_ui_render_action(&suspects[selected_index], cursor);
    }
    else if (key_code == BOARD_KEY_CODE_KEY0)
    {
      uint8_t followup_action = 0U;
      uint16_t promise_days = 0U;

      if (cursor == 6U)
      {
        page = ADMIN_PAGE_LIST;
        cursor = selected_index;
        admin_ui_render_list(suspects, suspect_count, cursor);
        return 1U;
      }

      if (cursor == 5U)
      {
        cursor = 1U; /* 遗失赔偿为高风险操作，默认停在 CANCEL。 */
        page = ADMIN_PAGE_CONFIRM;
        admin_ui_render_lost_confirm(&suspects[selected_index], cursor);
        return 1U;
      }

      if (cursor == 0U)
      {
        followup_action = LOAN_FOLLOWUP_ACTION_REMIND;
      }
      else if (cursor == 1U)
      {
        followup_action = LOAN_FOLLOWUP_ACTION_PROMISE;
        promise_days = LOAN_FOLLOWUP_PROMISE_DAYS_3;
      }
      else if (cursor == 2U)
      {
        followup_action = LOAN_FOLLOWUP_ACTION_PROMISE;
        promise_days = LOAN_FOLLOWUP_PROMISE_DAYS_7;
      }
      else if (cursor == 3U)
      {
        followup_action = LOAN_FOLLOWUP_ACTION_PROMISE;
        promise_days = LOAN_FOLLOWUP_PROMISE_DAYS_15;
      }
      else
      {
        followup_action = LOAN_FOLLOWUP_ACTION_UNREACHABLE;
      }

      (void)strncpy(action_reader,
                    suspects[selected_index].reader_id,
                    sizeof(action_reader) - 1U);
      action_reader[sizeof(action_reader) - 1U] = '\0';

      action_result = loan_service_update_overdue_followup(
          suspects[selected_index].book_id,
          followup_action,
          promise_days,
          now_epoch);

      save_ok = 0U;
      if (action_result.code == LOAN_RESULT_FOLLOWUP_UPDATED)
      {
        save_ok = admin_ui_save_all();
        printf("[%lu ms] ADMIN_UI_FOLLOWUP_OK book=%s reader=%s action=%u "
               "state=%s overdue_days=%u promised_epoch=%lu next_epoch=%lu "
               "flash_save=%u\r\n",
               (unsigned long)now_ms,
               action_result.book_id,
               action_reader,
               (unsigned int)followup_action,
               followup_state_text(action_result.followup_state),
               (unsigned int)action_result.overdue_days,
               (unsigned long)action_result.promised_return_epoch,
               (unsigned long)action_result.next_followup_epoch,
               (unsigned int)save_ok);
      }
      else
      {
        printf("[%lu ms] ADMIN_UI_FOLLOWUP_FAIL book=%s code=%d\r\n",
               (unsigned long)now_ms,
               suspects[selected_index].book_id,
               (int)action_result.code);
      }

      page = ADMIN_PAGE_FOLLOWUP_RESULT;
      cursor = 0U;
      lcd_fill(0, 104, 239, 319, WHITE);

      if ((action_result.code == LOAN_RESULT_FOLLOWUP_UPDATED) &&
          (save_ok != 0U))
      {
        lcd_show_string(16, 112, 220, 16, 16, "FOLLOWUP SAVED", RED);
        (void)snprintf(line, sizeof(line), "BOOK:%s", action_result.book_id);
        lcd_show_string(16, 146, 220, 16, 16, line, BLACK);
        (void)snprintf(line, sizeof(line), "STATE:%s",
                       followup_state_text(action_result.followup_state));
        lcd_show_string(16, 170, 220, 16, 16, line, DARKBLUE);
        (void)snprintf(line, sizeof(line), "NEXT:%lu",
                       (unsigned long)action_result.next_followup_epoch);
        lcd_show_string(16, 194, 220, 16, 16, line, DARKBLUE);
        lcd_show_string(16, 230, 220, 16, 16, "FINE SETTLED AT RETURN", BLACK);
      }
      else if (action_result.code == LOAN_RESULT_FOLLOWUP_UPDATED)
      {
        lcd_show_string(16, 112, 220, 16, 16, "RAM OK FLASH FAIL", RED);
        (void)snprintf(line, sizeof(line), "BOOK:%s", action_result.book_id);
        lcd_show_string(16, 146, 220, 16, 16, line, BLACK);
        lcd_show_string(16, 174, 220, 16, 16, "CHECK COM6 LOG", DARKBLUE);
      }
      else
      {
        lcd_show_string(16, 112, 220, 16, 16, "FOLLOWUP DENIED", RED);
        (void)snprintf(line, sizeof(line), "CODE:%d OVERDUE:%u",
                       (int)action_result.code,
                       (unsigned int)action_result.overdue_days);
        lcd_show_string(16, 150, 220, 16, 16, line, BLACK);
      }

      lcd_show_string(16, 290, 220, 16, 16, "K0 BACK TO ACTION", MAGENTA);
      return 1U;
    }
  }
  else if (page == ADMIN_PAGE_CONFIRM)
  {
    if ((key_code == BOARD_KEY_CODE_UP) ||
        (key_code == BOARD_KEY_CODE_KEY1))
    {
      cursor = (uint8_t)(cursor ^ 0x01U);
      lcd_fill(0, 224, 239, 276, WHITE);
      if (cursor == 0U)
      {
        lcd_show_string(24, 230, 210, 16, 16, "> CONFIRM LOST", RED);
        lcd_show_string(24, 254, 210, 16, 16, "  CANCEL", DARKBLUE);
      }
      else
      {
        lcd_show_string(24, 230, 210, 16, 16, "  CONFIRM LOST", DARKBLUE);
        lcd_show_string(24, 254, 210, 16, 16, "> CANCEL", BLACK);
      }
    }
    else if (key_code == BOARD_KEY_CODE_KEY0)
    {
      if (cursor == 1U)
      {
        page = ADMIN_PAGE_ACTION;
        cursor = 5U;
        admin_ui_render_action(&suspects[selected_index], cursor);
        return 1U;
      }

      (void)strncpy(action_reader,
                    suspects[selected_index].reader_id,
                    sizeof(action_reader) - 1U);
      action_reader[sizeof(action_reader) - 1U] = '\0';

      action_result = loan_service_admin_change_book_state(
          suspects[selected_index].book_id,
          LOAN_BOOK_EVENT_LOST,
          now_ms,
          now_epoch);

      save_ok = 0U;
      current_debt_x10 = 0U;
      if (action_result.code == LOAN_RESULT_BOOK_STATE_CHANGED)
      {
        save_ok = admin_ui_save_all();
        current_debt_x10 = loan_service_get_debt(action_reader);

        printf("[%lu ms] ADMIN_UI_LOST_OK book=%s reader=%s overdue_days=%u "
               "fine_x10=%lu compensation_x10=%lu debt_x10=%lu "
               "canceled_reservations=%u flash_save=%u\r\n",
               (unsigned long)now_ms,
               action_result.book_id,
               action_reader,
               (unsigned int)action_result.overdue_days,
               (unsigned long)action_result.fine_x10,
               (unsigned long)action_result.compensation_x10,
               (unsigned long)current_debt_x10,
               (unsigned int)action_result.canceled_reservation_count,
               (unsigned int)save_ok);

        if (action_result.canceled_reservation_count != 0U)
        {
          uint8_t cancel_index;
          uint8_t cancel_total = loan_service_get_last_cancel_count();

          for (cancel_index = 0U;
               (cancel_index < action_result.canceled_reservation_count) &&
               (cancel_index < cancel_total);
               cancel_index++)
          {
            printf("BOOK_RESERVE_CANCELLED book=%s reader=%s old_status=%u "
                   "reason=ITEM_LOST\r\n",
                   action_result.book_id,
                   loan_service_get_last_cancel_reader(cancel_index),
                   (unsigned int)loan_service_get_last_cancel_status(
                       cancel_index));
          }
        }
      }
      else
      {
        printf("[%lu ms] ADMIN_UI_LOST_FAIL book=%s code=%d old_state=%s\r\n",
               (unsigned long)now_ms,
               suspects[selected_index].book_id,
               (int)action_result.code,
               book_state_text(action_result.old_book_state));
      }

      page = ADMIN_PAGE_RESULT;
      cursor = 0U;
      lcd_fill(0, 104, 239, 319, WHITE);

      if ((action_result.code == LOAN_RESULT_BOOK_STATE_CHANGED) &&
          (save_ok != 0U))
      {
        lcd_show_string(16, 112, 220, 16, 16, "LOST SAVED", RED);
        (void)snprintf(line, sizeof(line), "BOOK:%s", action_result.book_id);
        lcd_show_string(16, 146, 220, 16, 16, line, BLACK);

        admin_ui_money(fine_text, sizeof(fine_text), action_result.fine_x10);
        admin_ui_money(compensation_text, sizeof(compensation_text),
                       action_result.compensation_x10);
        admin_ui_money(debt_text, sizeof(debt_text), current_debt_x10);

        (void)snprintf(line, sizeof(line), "FINE:%s COMP:%s",
                       fine_text, compensation_text);
        lcd_show_string(16, 174, 220, 16, 16, line, DARKBLUE);
        (void)snprintf(line, sizeof(line), "DEBT:%s CANCEL:%u",
                       debt_text,
                       (unsigned int)action_result.canceled_reservation_count);
        lcd_show_string(16, 198, 220, 16, 16, line, DARKBLUE);
        lcd_show_string(16, 230, 220, 16, 16, "RESERVE NOTICE IN UART", BLACK);
      }
      else if (action_result.code == LOAN_RESULT_BOOK_STATE_CHANGED)
      {
        lcd_show_string(16, 112, 220, 16, 16, "RAM OK FLASH FAIL", RED);
        (void)snprintf(line, sizeof(line), "BOOK:%s", action_result.book_id);
        lcd_show_string(16, 146, 220, 16, 16, line, BLACK);
        lcd_show_string(16, 174, 220, 16, 16, "CHECK COM6 LOG", DARKBLUE);
      }
      else
      {
        lcd_show_string(16, 112, 220, 16, 16, "LOST DENIED", RED);
        (void)snprintf(line, sizeof(line), "CODE:%d STATE:%s",
                       (int)action_result.code,
                       book_state_text(action_result.old_book_state));
        lcd_show_string(16, 150, 220, 16, 16, line, BLACK);
      }

      lcd_show_string(16, 290, 220, 16, 16, "K0 BACK TO LIST", MAGENTA);
      return 1U;
    }
  }
  else if (page == ADMIN_PAGE_FOLLOWUP_RESULT)
  {
    if (key_code == BOARD_KEY_CODE_KEY0)
    {
      suspect_count = loan_service_collect_lost_suspects(
          now_epoch, suspects, LOAN_MAX_RECORDS);

      if ((suspect_count == 0U) || (selected_index >= suspect_count))
      {
        cursor = 0U;
        page = ADMIN_PAGE_LIST;
        admin_ui_render_list(suspects, suspect_count, cursor);
      }
      else
      {
        cursor = 0U;
        page = ADMIN_PAGE_ACTION;
        admin_ui_render_action(&suspects[selected_index], cursor);
      }
    }
  }
  else if (page == ADMIN_PAGE_RESULT)
  {
    if (key_code == BOARD_KEY_CODE_KEY0)
    {
      suspect_count = loan_service_collect_lost_suspects(
          now_epoch, suspects, LOAN_MAX_RECORDS);
      cursor = 0U;
      page = ADMIN_PAGE_LIST;
      admin_ui_render_list(suspects, suspect_count, cursor);
    }
  }

  return 1U;
}

/*
 * CubeIDE 使用 GCC/newlib：printf 最终会调用 _write。
 * 这里把标准输出重定向到 USART1，而不是输出到电脑文件。
 */
int _write(int file, char *ptr, int len)
{
  (void)file;
  HAL_UART_Transmit(&huart1, (uint8_t *)ptr, (uint16_t)len, 100);
  return len;
}
/* USER CODE END 4 */

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* User can add his own implementation to report the HAL error return state */
  __disable_irq();
  while (1)
  {
  }
  /* USER CODE END Error_Handler_Debug */
}
#ifdef USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     ex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */
