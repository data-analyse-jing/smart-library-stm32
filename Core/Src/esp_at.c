#include "esp_at.h"
#include "stm32f1xx_hal.h"
#include <stdio.h>
#include <string.h>

/*
 * ESP-01S AT 模块（USART3: TX=PB10 接 ESP RX，RX=PB11 接 ESP TX，3.3V TTL）。
 * 接收使用 USART3 中断 + 环形缓冲，避免主循环轮询漏字节；
 * 发送仍为阻塞写法，仅用于 AT 测试阶段。
 */

#define ESP_RX_RING_SIZE 1024U

static volatile uint8_t s_esp_rx_ring[ESP_RX_RING_SIZE];
static volatile uint16_t s_esp_rx_head = 0U;
static volatile uint16_t s_esp_rx_tail = 0U;
static volatile uint32_t s_esp_rx_drop = 0U;

static uint32_t esp_at_calc_brr(uint32_t baud)
{
    uint32_t pclk1 = HAL_RCC_GetPCLK1Freq();
    uint32_t div_x100 = (pclk1 * 100U) / (16U * baud);
    uint32_t mant = div_x100 / 100U;
    uint32_t frac = ((div_x100 % 100U) * 16U + 50U) / 100U;

    if (frac >= 16U)
    {
        frac -= 16U;
        mant++;
    }
    return (mant << 4) | frac;
}

void esp_at_init(void)
{
    GPIO_InitTypeDef gpio = {0};

    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_USART3_CLK_ENABLE();

    gpio.Pin = GPIO_PIN_10;
    gpio.Mode = GPIO_MODE_AF_PP;
    gpio.Speed = GPIO_SPEED_FREQ_HIGH;
    HAL_GPIO_Init(GPIOB, &gpio);

    gpio.Pin = GPIO_PIN_11;
    gpio.Mode = GPIO_MODE_INPUT;
    gpio.Pull = GPIO_PULLUP;
    HAL_GPIO_Init(GPIOB, &gpio);

    USART3->CR1 = 0U;
    USART3->CR2 = 0U;
    USART3->CR3 = 0U;
    USART3->BRR = esp_at_calc_brr(115200U);
    /* UE 使能 USART，TE/RE 收发，RXNEIE 打开接收中断。 */
    USART3->CR1 = USART_CR1_UE | USART_CR1_TE | USART_CR1_RE | USART_CR1_RXNEIE;

    s_esp_rx_head = 0U;
    s_esp_rx_tail = 0U;
    s_esp_rx_drop = 0U;

    HAL_NVIC_SetPriority(USART3_IRQn, 2U, 0U);
    HAL_NVIC_EnableIRQ(USART3_IRQn);
}

void esp_at_set_baud(uint32_t baud)
{
    USART3->CR1 &= ~USART_CR1_UE;
    USART3->BRR = esp_at_calc_brr(baud);
    USART3->CR1 |= USART_CR1_UE;
}

/* 每个收到的字节先存进环形缓冲；缓冲满时只计数丢弃，不覆盖旧数据。 */
void USART3_IRQHandler(void)
{
    uint32_t sr = USART3->SR;

    if ((sr & (USART_SR_RXNE | USART_SR_ORE | USART_SR_NE | USART_SR_FE)) != 0U)
    {
        uint8_t data = (uint8_t)USART3->DR; /* 读 SR 再读 DR，同时清掉 ORE/NE/FE */
        if ((sr & USART_SR_RXNE) != 0U)
        {
            uint16_t next_head = (uint16_t)((s_esp_rx_head + 1U) % ESP_RX_RING_SIZE);
            if (next_head != s_esp_rx_tail)
            {
                s_esp_rx_ring[s_esp_rx_head] = data;
                s_esp_rx_head = next_head;
            }
            else
            {
                s_esp_rx_drop++;
            }
        }
    }
}

static void esp_at_send_raw(const char *text)
{
    while (*text != '\0')
    {
        while ((USART3->SR & USART_SR_TXE) == 0U)
        {
        }
        USART3->DR = (uint8_t)(*text);
        text++;
    }
    while ((USART3->SR & USART_SR_TC) == 0U)
    {
    }
}

static void esp_at_ring_clear(void)
{
    s_esp_rx_tail = s_esp_rx_head;
}

static uint8_t esp_at_ring_pop(uint8_t *value);

/* 等待命令响应期间收集的原始字节（保留 0x00，便于解析 MQTT 二进制报文）。 */
static char s_wait_raw[1024];
static uint16_t s_wait_raw_len = 0U;

void esp_at_rx_log_clear(void)
{
    s_wait_raw_len = 0U;
    s_wait_raw[0] = '\0';
}

static void esp_at_wait_raw_append(uint8_t b)
{
    if (s_wait_raw_len < (uint16_t)(sizeof(s_wait_raw) - 1U))
    {
        s_wait_raw[s_wait_raw_len++] = (char)b;
        s_wait_raw[s_wait_raw_len] = '\0';
    }
}

static uint8_t esp_at_raw_contains(const char *tok, uint16_t tok_len)
{
    uint16_t i;
    if ((tok == 0) || (tok_len == 0U) || (s_wait_raw_len < tok_len))
    {
        return 0U;
    }
    for (i = 0U; (uint16_t)(i + tok_len) <= s_wait_raw_len; i++)
    {
        if (memcmp(&s_wait_raw[i], tok, tok_len) == 0)
        {
            return 1U;
        }
    }
    return 0U;
}

static void esp_at_resp_append(char *resp, uint16_t resp_size, uint16_t *out_len, uint8_t b)
{
    if ((resp == 0) || (resp_size == 0U))
    {
        return;
    }
    if ((b >= 0x20U) && (b < 0x7FU))
    {
        if ((uint16_t)(*out_len + 1U) < resp_size)
        {
            resp[*out_len] = (char)b;
            (*out_len)++;
        }
    }
    else if (b == '\n')
    {
        if ((*out_len > 0U) && ((uint16_t)(*out_len + 1U) < resp_size) &&
            (resp[*out_len - 1U] != ' '))
        {
            resp[*out_len] = ' ';
            (*out_len)++;
        }
    }
    else if (b != '\r')
    {
        if ((uint16_t)(*out_len + 1U) < resp_size)
        {
            resp[*out_len] = '.';
            (*out_len)++;
        }
    }
}

uint8_t esp_at_wait_token(const char *tok1, uint16_t tok1_len,
                          const char *tok2, uint16_t tok2_len,
                          char *resp, uint16_t resp_size, uint32_t timeout_ms)
{
    uint32_t start_tick = HAL_GetTick();
    uint16_t out_len = 0U;
    uint8_t b;
    uint8_t found = 0U;

    if ((resp != 0) && (resp_size > 0U))
    {
        resp[0] = '\0';
    }

    while ((HAL_GetTick() - start_tick) < timeout_ms)
    {
        while (esp_at_ring_pop(&b) != 0U)
        {
            esp_at_wait_raw_append(b);
            esp_at_resp_append(resp, resp_size, &out_len, b);
        }
        if ((tok1 != 0) && (esp_at_raw_contains(tok1, tok1_len) != 0U))
        {
            found = 1U;
            break;
        }
        if ((tok2 != 0) && (esp_at_raw_contains(tok2, tok2_len) != 0U))
        {
            found = 2U;
            break;
        }
    }

    if ((resp != 0) && (resp_size > 0U))
    {
        resp[out_len] = '\0';
    }
    return found;
}

void esp_at_send_bytes(const uint8_t *data, uint16_t len)
{
    uint16_t i;
    for (i = 0U; i < len; i++)
    {
        while ((USART3->SR & USART_SR_TXE) == 0U)
        {
        }
        USART3->DR = data[i];
    }
    while ((USART3->SR & USART_SR_TC) == 0U)
    {
    }
}

uint8_t esp_at_cipsend(const uint8_t *data, uint16_t len,
                       char *resp, uint16_t resp_size, uint32_t timeout_ms)
{
    char cmd[32];
    uint8_t r;

    if ((resp != 0) && (resp_size > 0U))
    {
        resp[0] = '\0';
    }
    esp_at_rx_log_clear();
    (void)snprintf(cmd, sizeof(cmd), "AT+CIPSEND=%u\r\n", (unsigned int)len);
    esp_at_send_raw(cmd);
    r = esp_at_wait_token(">", 1U, 0, 0U, resp, resp_size, 2000U);
    if (r != 1U)
    {
        return 0U;
    }

    /* 收到 ">" 提示后再发二进制载荷；提示文本不留在本次日志里。 */
    esp_at_rx_log_clear();
    if ((resp != 0) && (resp_size > 0U))
    {
        resp[0] = '\0';
    }
    esp_at_send_bytes(data, len);
    r = esp_at_wait_token("SEND OK", 7U, "ERROR", 5U, resp, resp_size, timeout_ms);
    return r;
}

int16_t esp_at_parse_ipd(uint8_t *out, uint16_t out_size)
{
    uint16_t i;
    for (i = 0U; (uint16_t)(i + 5U) <= s_wait_raw_len; i++)
    {
        if (memcmp(&s_wait_raw[i], "+IPD,", 5U) == 0)
        {
            uint16_t j = (uint16_t)(i + 5U);
            uint16_t n = 0U;
            while ((j < s_wait_raw_len) && (s_wait_raw[j] >= '0') && (s_wait_raw[j] <= '9'))
            {
                n = (uint16_t)(n * 10U + (uint16_t)(s_wait_raw[j] - '0'));
                j++;
            }
            if ((j < s_wait_raw_len) && (s_wait_raw[j] == ':') &&
                ((uint32_t)j + 1U + (uint32_t)n <= (uint32_t)s_wait_raw_len))
            {
                uint16_t copy_len = (n < out_size) ? n : out_size;
                (void)memcpy(out, &s_wait_raw[j + 1U], copy_len);
                return (int16_t)n;
            }
        }
    }
    return -1;
}

static uint8_t esp_at_ring_pop(uint8_t *value)
{
    if (s_esp_rx_tail == s_esp_rx_head)
    {
        return 0U;
    }
    *value = s_esp_rx_ring[s_esp_rx_tail];
    s_esp_rx_tail = (uint16_t)((s_esp_rx_tail + 1U) % ESP_RX_RING_SIZE);
    return 1U;
}

uint8_t esp_at_command(const char *cmd, char *resp, uint16_t resp_size,
                       uint32_t timeout_ms)
{
    static char raw[1024];
    uint16_t raw_len = 0U;
    uint16_t out_len = 0U;
    uint32_t start_tick;
    uint32_t drain_tick = 0U;
    uint8_t got_ok = 0U;
    uint8_t got_err = 0U;
    uint8_t draining = 0U;
    uint8_t b;
    uint16_t i;

    if ((resp == 0) || (resp_size == 0U) || (cmd == 0))
    {
        return 0U;
    }
    resp[0] = '\0';

    esp_at_ring_clear();
    esp_at_send_raw(cmd);

    start_tick = HAL_GetTick();
    while ((HAL_GetTick() - start_tick) < timeout_ms)
    {
        while (esp_at_ring_pop(&b) != 0U)
        {
            if (raw_len < (uint16_t)sizeof(raw))
            {
                raw[raw_len++] = (char)b;
            }

            if ((b >= 0x20U) && (b < 0x7FU))
            {
                if ((out_len + 1U) < resp_size)
                {
                    resp[out_len++] = (char)b;
                }
            }
            else if (b == '\n')
            {
                if ((out_len > 0U) && ((out_len + 1U) < resp_size) &&
                    (resp[out_len - 1U] != ' '))
                {
                    resp[out_len++] = ' ';
                }
            }
            else if (b != '\r')
            {
                if ((out_len + 1U) < resp_size)
                {
                    resp[out_len++] = '.';
                }
            }
        }

        /* 在已收数据中检查 OK / ERROR / FAIL 关键字。 */
        for (i = 0U; i < raw_len; i++)
        {
            if (((i + 1U) < raw_len) && (raw[i] == 'O') && (raw[i + 1U] == 'K'))
            {
                got_ok = 1U;
            }
            if (((i + 4U) < raw_len) && (raw[i] == 'E') && (raw[i + 1U] == 'R') &&
                (raw[i + 2U] == 'R') && (raw[i + 3U] == 'O') && (raw[i + 4U] == 'R'))
            {
                got_err = 1U;
            }
            if (((i + 3U) < raw_len) && (raw[i] == 'F') && (raw[i + 1U] == 'A') &&
                (raw[i + 2U] == 'I') && (raw[i + 3U] == 'L'))
            {
                got_err = 1U;
            }
        }

        if ((got_ok != 0U) || (got_err != 0U))
        {
            /* 收到结束关键字后再等 50 ms，把尾部换行等字节收干净。 */
            if (draining == 0U)
            {
                draining = 1U;
                drain_tick = HAL_GetTick();
            }
            else if ((HAL_GetTick() - drain_tick) >= 50U)
            {
                /* 把等待期间进入环形缓冲的剩余字节也搬出来。 */
                while (esp_at_ring_pop(&b) != 0U)
                {
                    if ((b >= 0x20U) && (b < 0x7FU) && ((out_len + 1U) < resp_size))
                    {
                        resp[out_len++] = (char)b;
                    }
                }
                break;
            }
        }
    }

    resp[out_len] = '\0';

    if (got_ok != 0U)
    {
        return 1U;
    }
    if (got_err != 0U)
    {
        return 2U;
    }
    return 0U;
}