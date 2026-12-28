#include "rc522.h"
#include "delay.h"

/*
 * 引脚电平操作宏：
 * CS 低电平表示选中 RC522；SCK/MOSI/RST 均由 STM32 主动输出。
 */
#define RC522_CS_LOW()   HAL_GPIO_WritePin(RC522_CS_GPIO_Port, RC522_CS_Pin, GPIO_PIN_RESET)
#define RC522_CS_HIGH()  HAL_GPIO_WritePin(RC522_CS_GPIO_Port, RC522_CS_Pin, GPIO_PIN_SET)
#define RC522_SCK_LOW()  HAL_GPIO_WritePin(RC522_SCK_GPIO_Port, RC522_SCK_Pin, GPIO_PIN_RESET)
#define RC522_SCK_HIGH() HAL_GPIO_WritePin(RC522_SCK_GPIO_Port, RC522_SCK_Pin, GPIO_PIN_SET)
#define RC522_MOSI_LOW() HAL_GPIO_WritePin(RC522_MOSI_GPIO_Port, RC522_MOSI_Pin, GPIO_PIN_RESET)
#define RC522_MOSI_HIGH() HAL_GPIO_WritePin(RC522_MOSI_GPIO_Port, RC522_MOSI_Pin, GPIO_PIN_SET)
#define RC522_RST_LOW()  HAL_GPIO_WritePin(RC522_RST_GPIO_Port, RC522_RST_Pin, GPIO_PIN_RESET)
#define RC522_RST_HIGH() HAL_GPIO_WritePin(RC522_RST_GPIO_Port, RC522_RST_Pin, GPIO_PIN_SET)
#define RC522_MISO_READ() (HAL_GPIO_ReadPin(RC522_MISO_GPIO_Port, RC522_MISO_Pin) == GPIO_PIN_SET)

/*
 * 软件 SPI 收发一个字节。
 * 协议顺序：高位先传；先放 MOSI 数据，再产生 SCK 上升沿，
 * 并在高电平期间读取 MISO。当前使用低速延时，优先保证接线验证稳定。
 */
static uint8_t rc522_spi_transfer(uint8_t tx_data)
{
    uint8_t rx_data = 0U;
    uint8_t bit_index;

    for (bit_index = 0U; bit_index < 8U; bit_index++)
    {
        if ((tx_data & 0x80U) != 0U)
        {
            RC522_MOSI_HIGH();
        }
        else
        {
            RC522_MOSI_LOW();
        }
        tx_data = (uint8_t)(tx_data << 1);

        delay_us(1U);
        RC522_SCK_HIGH();
        delay_us(1U);

        rx_data = (uint8_t)(rx_data << 1);
        if (RC522_MISO_READ())
        {
            rx_data |= 0x01U;
        }

        RC522_SCK_LOW();
        delay_us(1U);
    }

    return rx_data;
}

/* CS 拉低后，RC522 开始接收一次 SPI 访问；结束后必须拉高释放总线。 */
static void rc522_cs_select(void)
{
    RC522_CS_LOW();
    delay_us(5U);
}

static void rc522_cs_deselect(void)
{
    delay_us(5U);
    RC522_CS_HIGH();
}

void rc522_write_reg(uint8_t addr, uint8_t value)
{
    uint8_t address_byte = (uint8_t)((addr << 1) & 0x7EU);

    rc522_cs_select();
    (void)rc522_spi_transfer(address_byte);
    (void)rc522_spi_transfer(value);
    rc522_cs_deselect();
}

uint8_t rc522_read_reg(uint8_t addr)
{
    uint8_t address_byte = (uint8_t)(((addr << 1) & 0x7EU) | 0x80U);
    uint8_t value;

    rc522_cs_select();
    (void)rc522_spi_transfer(address_byte);
    value = rc522_spi_transfer(0x00U);
    rc522_cs_deselect();

    return value;
}

uint8_t rc522_read_version(void)
{
    return rc522_read_reg(RC522_VERSION_REG);
}

static void rc522_set_bits(uint8_t addr, uint8_t mask)
{
    rc522_write_reg(addr, (uint8_t)(rc522_read_reg(addr) | mask));
}

static void rc522_clear_bits(uint8_t addr, uint8_t mask)
{
    rc522_write_reg(addr, (uint8_t)(rc522_read_reg(addr) & (uint8_t)(~mask)));
}

/*
 * 执行一次“发送并接收”。
 * tx_last_bits 表示发送最后一个字节中的有效位数：
 * REQA 是短帧，只有 7 位，因此传 7；普通完整命令传 0（表示 8 位）。
 * rx_bits 返回 RC522 实际收到的位数，而不是字节数。
 */
static rc522_result_t rc522_transceive(uint8_t tx_last_bits,
                                      const uint8_t *tx_data,
                                      uint8_t tx_len,
                                      uint8_t *rx_data,
                                      uint8_t rx_capacity,
                                      uint16_t *rx_bits)
{
    uint8_t irq_value = 0U;
    uint8_t fifo_level;
    uint8_t last_bits;
    uint8_t read_count;
    uint8_t index;
    uint32_t deadline;

    /* 允许收发结束、接收错误和定时器中断标志；本驱动不使用 NVIC 中断。 */
    rc522_write_reg(RC522_COM_IEN_REG, 0x77U | 0x80U);

    /* ComIrqReg 的中断标志通过写 1 清除，0x7F 清除当前主要标志。 */
    rc522_write_reg(RC522_COM_IRQ_REG, 0x7FU);

    /* 清空 FIFO。 */
    rc522_set_bits(RC522_FIFO_LEVEL_REG, 0x80U);

    /* 先让 RC522 进入空闲命令，再把本次发送数据写入 FIFO。 */
    rc522_write_reg(RC522_COMMAND_REG, RC522_PCD_IDLE);
    for (index = 0U; index < tx_len; index++)
    {
        rc522_write_reg(RC522_FIFO_DATA_REG, tx_data[index]);
    }

    /* TxLastBits 位于 BitFramingReg 低 3 位；StartSend 是最高位 0x80。 */
    rc522_write_reg(RC522_BIT_FRAMING_REG, (uint8_t)(tx_last_bits & 0x07U));
    rc522_write_reg(RC522_COMMAND_REG, RC522_PCD_TRANSCEIVE);
    rc522_set_bits(RC522_BIT_FRAMING_REG, 0x80U);

    /* 用系统滴答定时器做 MCU 侧超时，避免无卡时永久死等。 */
    deadline = HAL_GetTick() + 30U;
    do
    {
        irq_value = rc522_read_reg(RC522_COM_IRQ_REG);

        /* 0x30：收发/空闲类完成标志；0x01：RC522 定时器超时标志。 */
        if ((irq_value & (0x30U | 0x01U)) != 0U)
        {
            break;
        }
    } while ((int32_t)(deadline - HAL_GetTick()) > 0);

    rc522_clear_bits(RC522_BIT_FRAMING_REG, 0x80U);

    /* 没有收到卡片响应时，对业务层返回“无卡”，而不是硬件错误。 */
    if ((irq_value & 0x30U) == 0U)
    {
        return RC522_NO_CARD;
    }

    /* ErrorReg 中协议、奇偶、冲突、缓冲溢出等错误位非 0 时，本次帧无效。 */
    if ((rc522_read_reg(RC522_ERROR_REG) & 0x1BU) != 0U)
    {
        return RC522_ERROR;
    }

    fifo_level = rc522_read_reg(RC522_FIFO_LEVEL_REG);
    last_bits = (uint8_t)(rc522_read_reg(RC522_CONTROL_REG) & 0x07U);

    if (fifo_level > rx_capacity)
    {
        return RC522_ERROR;
    }

    read_count = fifo_level;
    for (index = 0U; index < read_count; index++)
    {
        rx_data[index] = rc522_read_reg(RC522_FIFO_DATA_REG);
    }

    if (last_bits != 0U)
    {
        *rx_bits = (uint16_t)((fifo_level - 1U) * 8U + last_bits);
    }
    else
    {
        *rx_bits = (uint16_t)(fifo_level * 8U);
    }

    return RC522_OK;
}

/* REQA：寻找天线区内处于 IDLE 状态的 ISO14443A 卡片。 */
static rc522_result_t rc522_request_a(uint8_t atqa[2])
{
    uint8_t request_command = RC522_PICC_REQA;
    uint16_t response_bits = 0U;
    rc522_result_t result;

    result = rc522_transceive(7U,
                              &request_command,
                              1U,
                              atqa,
                              2U,
                              &response_bits);

    if ((result != RC522_OK) || (response_bits != 16U))
    {
        return RC522_NO_CARD;
    }

    return RC522_OK;
}

/* 防冲突：发送 0x93 0x20，卡片返回 4 字节 UID 和 1 字节 BCC 校验。 */
static rc522_result_t rc522_anticollision(uint8_t uid[4])
{
    uint8_t command[2];
    uint8_t response[5] = {0};
    uint8_t bcc = 0U;
    uint8_t index;
    uint16_t response_bits = 0U;
    rc522_result_t result;

    command[0] = RC522_PICC_ANTICOLL1;
    command[1] = 0x20U;

    result = rc522_transceive(0U,
                              command,
                              2U,
                              response,
                              sizeof(response),
                              &response_bits);

    if ((result != RC522_OK) || (response_bits != 40U))
    {
        return RC522_ERROR;
    }

    for (index = 0U; index < 4U; index++)
    {
        uid[index] = response[index];
        bcc = (uint8_t)(bcc ^ response[index]);
    }

    /* BCC 等于 4 个 UID 字节逐位异或，不匹配说明数据可能受干扰。 */
    if (bcc != response[4])
    {
        return RC522_ERROR;
    }

    return RC522_OK;
}

rc522_result_t rc522_read_uid(uint8_t uid[4])
{
    uint8_t atqa[2] = {0};
    rc522_result_t result;

    result = rc522_request_a(atqa);
    if (result != RC522_OK)
    {
        return result;
    }

    return rc522_anticollision(uid);
}

/*
 * FIFO 写入/回读自检：不依赖射频和卡片，只验证主机到 FIFO 数据寄存器的连续写入。
 * 返回写入后 FIFOLevel；data_out 返回实际从 FIFO 读出的字节。
 */
uint8_t rc522_fifo_selftest(uint8_t data_out[8])
{
    static const uint8_t test_pattern[5] = {0xA5U, 0x5AU, 0x01U, 0x02U, 0x03U};
    uint8_t index;
    uint8_t level;
    uint8_t read_count;

    rc522_set_bits(RC522_FIFO_LEVEL_REG, 0x80U);

    for (index = 0U; index < sizeof(test_pattern); index++)
    {
        rc522_write_reg(RC522_FIFO_DATA_REG, test_pattern[index]);
    }

    level = rc522_read_reg(RC522_FIFO_LEVEL_REG);
    read_count = (level > 8U) ? 8U : level;

    for (index = 0U; index < read_count; index++)
    {
        data_out[index] = rc522_read_reg(RC522_FIFO_DATA_REG);
    }

    /* 清空剩余测试数据，避免影响后续寻卡。 */
    rc522_set_bits(RC522_FIFO_LEVEL_REG, 0x80U);
    return level;
}

/*
 * 诊断专用：只发送一次 REQA/WUPA，并在停止状态机前冻结现场。
 * 与正式读卡函数分开，避免错误标志和 FIFO 被后续重试自动清掉。
 */
static void rc522_diag_transfer(const uint8_t *tx_data,
                               uint8_t tx_len,
                               uint8_t tx_last_bits,
                               uint8_t rx_gain,
                               rc522_diag_t *diag)
{
    uint8_t index;
    uint8_t read_count;
    uint32_t deadline;

    if ((tx_data == 0) || (tx_len == 0U) || (tx_len > 8U))
    {
        return;
    }

    for (index = 0U; index < sizeof(diag->fifo_data); index++)
    {
        diag->fifo_data[index] = 0U;
    }
    diag->command = tx_data[0];
    diag->gain = rx_gain;
    diag->irq = 0U;
    diag->error = 0U;
    diag->status1 = 0U;
    diag->status2 = 0U;
    diag->fifo_level = 0U;
    diag->control = 0U;
    diag->coll = 0U;
    diag->timer_count = 0U;
    diag->fifo_count = 0U;

    rc522_write_reg(RC522_RF_CFG_REG, rx_gain);
    rc522_write_reg(RC522_COM_IEN_REG, 0x77U | 0x80U);
    rc522_write_reg(RC522_COM_IRQ_REG, 0x7FU);
    rc522_set_bits(RC522_FIFO_LEVEL_REG, 0x80U);
    rc522_write_reg(RC522_COMMAND_REG, RC522_PCD_IDLE);
    for (index = 0U; index < tx_len; index++)
    {
        rc522_write_reg(RC522_FIFO_DATA_REG, tx_data[index]);
    }
    rc522_write_reg(RC522_BIT_FRAMING_REG, (uint8_t)(tx_last_bits & 0x07U));
    rc522_write_reg(RC522_COMMAND_REG, RC522_PCD_TRANSCEIVE);
    rc522_set_bits(RC522_BIT_FRAMING_REG, 0x80U);

    deadline = HAL_GetTick() + 40U;
    do
    {
        diag->irq = rc522_read_reg(RC522_COM_IRQ_REG);

        /* Rx=0x20、Idle=0x10、Err=0x02、Timer=0x01。 */
        if ((diag->irq & 0x33U) != 0U)
        {
            break;
        }
    } while ((int32_t)(deadline - HAL_GetTick()) > 0);

    /* 必须在停止命令和启动下一次接收前读取错误/FIFO 现场。 */
    diag->error = rc522_read_reg(RC522_ERROR_REG);
    diag->status1 = rc522_read_reg(RC522_STATUS1_REG);
    diag->status2 = rc522_read_reg(RC522_STATUS2_REG);
    diag->fifo_level = rc522_read_reg(RC522_FIFO_LEVEL_REG);
    diag->control = rc522_read_reg(RC522_CONTROL_REG);
    diag->coll = rc522_read_reg(RC522_COLL_REG);
    diag->timer_count = (uint16_t)(((uint16_t)rc522_read_reg(RC522_T_COUNTER_H_REG) << 8) |
                                  rc522_read_reg(RC522_T_COUNTER_L_REG));

    read_count = diag->fifo_level;
    if (read_count > (uint8_t)sizeof(diag->fifo_data))
    {
        read_count = (uint8_t)sizeof(diag->fifo_data);
    }
    diag->fifo_count = read_count;

    for (index = 0U; index < read_count; index++)
    {
        diag->fifo_data[index] = rc522_read_reg(RC522_FIFO_DATA_REG);
    }

    rc522_clear_bits(RC522_BIT_FRAMING_REG, 0x80U);
    rc522_write_reg(RC522_COMMAND_REG, RC522_PCD_IDLE);
}

void rc522_diag_request(uint8_t request_command, uint8_t rx_gain, rc522_diag_t *diag)
{
    rc522_diag_transfer(&request_command, 1U, 7U, rx_gain, diag);
}

/*
 * 诊断专用防冲突：必须在 REQA/WUPA 已收到 ATQA、卡片进入 READY 后立即调用。
 * 发送 0x93 0x20，预期卡片返回 4 字节 UID + 1 字节 BCC，共 5 字节。
 */
rc522_result_t rc522_diag_anticollision(uint8_t uid[4],
                                        uint8_t *bcc_received,
                                        uint8_t *bcc_calculated,
                                        rc522_diag_t *diag)
{
    uint8_t command[2] = {RC522_PICC_ANTICOLL1, 0x20U};
    uint8_t bcc = 0U;
    uint8_t index;

    rc522_diag_transfer(command, sizeof(command), 0U, 0x48U, diag);

    if (bcc_received != 0)
    {
        *bcc_received = 0U;
    }
    if (bcc_calculated != 0)
    {
        *bcc_calculated = 0U;
    }

    if (((diag->irq & 0x20U) == 0U) || (diag->fifo_count < 5U))
    {
        return RC522_NO_CARD;
    }

    for (index = 0U; index < 4U; index++)
    {
        uid[index] = diag->fifo_data[index];
        bcc = (uint8_t)(bcc ^ uid[index]);
    }

    if (bcc_received != 0)
    {
        *bcc_received = diag->fifo_data[4];
    }
    if (bcc_calculated != 0)
    {
        *bcc_calculated = bcc;
    }

    return (diag->fifo_data[4] == bcc) ? RC522_OK : RC522_ERROR;
}

/*
 * 关闭再打开发射载波。无源 S50 卡片靠 RF 场取电，载波短暂消失后卡片会掉电复位，
 * 可避免只做 ANTICOLLISION、未走 SELECT/HALT 时卡片停留在协议中间状态。
 * 这是演示阶段的“卡片会话复位”；正式多卡业务仍建议实现 SELECT + HLTA 状态流程。
 */
void rc522_rf_field_reset(void)
{
    rc522_clear_bits(RC522_TX_CONTROL_REG, 0x03U);
    delay_ms(20U);
    rc522_set_bits(RC522_TX_CONTROL_REG, 0x03U);
    delay_ms(5U);
}

void rc522_init(void)
{
    GPIO_InitTypeDef gpio_init = {0};

    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOF_CLK_ENABLE();

    /* 空闲电平：CS=1 不选中，SCK=0（SPI 模式 0），MOSI=0，RST=1 正常运行。 */
    RC522_CS_HIGH();
    RC522_SCK_LOW();
    RC522_MOSI_LOW();
    RC522_RST_HIGH();

    gpio_init.Mode = GPIO_MODE_OUTPUT_PP;
    gpio_init.Pull = GPIO_NOPULL;
    gpio_init.Speed = GPIO_SPEED_FREQ_HIGH;

    gpio_init.Pin = RC522_CS_Pin;
    HAL_GPIO_Init(RC522_CS_GPIO_Port, &gpio_init);

    gpio_init.Pin = RC522_SCK_Pin;
    HAL_GPIO_Init(RC522_SCK_GPIO_Port, &gpio_init);

    gpio_init.Pin = RC522_MOSI_Pin;
    HAL_GPIO_Init(RC522_MOSI_GPIO_Port, &gpio_init);

    gpio_init.Pin = RC522_RST_Pin;
    HAL_GPIO_Init(RC522_RST_GPIO_Port, &gpio_init);

    /* MISO 配置为输入，由 RC522 在被选中时驱动。 */
    gpio_init.Pin = RC522_MISO_Pin;
    gpio_init.Mode = GPIO_MODE_INPUT;
    gpio_init.Pull = GPIO_NOPULL;
    gpio_init.Speed = GPIO_SPEED_FREQ_HIGH;
    HAL_GPIO_Init(RC522_MISO_GPIO_Port, &gpio_init);

    /*
     * 硬复位：NRSTPD 拉低进入复位/掉电状态，再拉高启动内部复位。
     * 延时取保守值，后续可用示波器或模块稳定性测试再缩短。[参考值-非验收线]
     */
    RC522_RST_LOW();
    delay_ms(5U);
    RC522_RST_HIGH();
    delay_ms(50U);

    /* 再发一次软复位命令，确保寄存器回到默认状态。 */
    rc522_write_reg(RC522_COMMAND_REG, RC522_PCD_RESET);
    delay_ms(50U);

    /* 显式固定为 106 kbit/s、收发不启用 CRC，并写入常见调制宽度参数。 */
    rc522_write_reg(RC522_TX_MODE_REG, 0x00U);
    rc522_write_reg(RC522_RX_MODE_REG, 0x00U);
    rc522_write_reg(RC522_MOD_WIDTH_REG, 0x26U);

    /*
     * 定时器与调制参数采用常见 MFRC522 驱动配置：
     * TAuto=1，定时器在发送结束后自动启动；
     * 100% ASK 调制；ModeReg 配置 CRC 初值相关默认模式。
     * 这些值先用于 UID 读取，不代表已完成射频指标测量。[参考值-非验收线]
     */
    rc522_write_reg(RC522_T_MODE_REG, 0x80U);
    rc522_write_reg(RC522_T_PRESCALER_REG, 0xA9U);
    rc522_write_reg(RC522_T_RELOAD_H_REG, 0x03U);
    rc522_write_reg(RC522_T_RELOAD_L_REG, 0xE8U);
    rc522_write_reg(RC522_TX_ASK_REG, 0x40U);
    rc522_write_reg(RC522_MODE_REG, 0x3DU);

    /* RFCfgReg 采用常见驱动/兼容芯片资料中的 0x48；诊断循环会再对比其他增益。 */
    rc522_write_reg(RC522_RF_CFG_REG, 0x48U);

    /* 打开天线发送脚 Tx1/Tx2。 */
    rc522_set_bits(RC522_TX_CONTROL_REG, 0x03U);
}
