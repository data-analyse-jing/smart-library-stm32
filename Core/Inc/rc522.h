#ifndef __RC522_H
#define __RC522_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"

/*
 * 当前软件 SPI 接线（精英 STM32F103ZET6 板）：
 * PA4 -> RC522 SDA/NSS/CS
 * PA5 -> RC522 SCK
 * PA6 -> RC522 MISO
 * PA7 -> RC522 MOSI
 * PF0 -> RC522 RST/NRSTPD
 * IRQ 悬空，VCC 接 3.3V，GND 与开发板共地。
 */

#define RC522_CS_Pin        GPIO_PIN_4
#define RC522_CS_GPIO_Port  GPIOA
#define RC522_SCK_Pin       GPIO_PIN_5
#define RC522_SCK_GPIO_Port GPIOA
#define RC522_MISO_Pin      GPIO_PIN_6
#define RC522_MISO_GPIO_Port GPIOA
#define RC522_MOSI_Pin      GPIO_PIN_7
#define RC522_MOSI_GPIO_Port GPIOA
#define RC522_RST_Pin       GPIO_PIN_0
#define RC522_RST_GPIO_Port GPIOF

/* MFRC522 常用寄存器地址，地址来源：MFRC522 数据手册寄存器表。 */
#define RC522_COMMAND_REG       0x01U
#define RC522_COM_IEN_REG       0x02U
#define RC522_COM_IRQ_REG       0x04U
#define RC522_ERROR_REG         0x06U
#define RC522_STATUS1_REG       0x07U
#define RC522_STATUS2_REG       0x08U
#define RC522_FIFO_DATA_REG     0x09U
#define RC522_FIFO_LEVEL_REG    0x0AU
#define RC522_CONTROL_REG       0x0CU
#define RC522_BIT_FRAMING_REG   0x0DU
#define RC522_COLL_REG          0x0EU
#define RC522_MODE_REG          0x11U
#define RC522_TX_MODE_REG       0x12U
#define RC522_RX_MODE_REG       0x13U
#define RC522_TX_CONTROL_REG    0x14U
#define RC522_TX_ASK_REG        0x15U
#define RC522_MOD_WIDTH_REG     0x24U
#define RC522_RF_CFG_REG        0x26U
#define RC522_T_MODE_REG        0x2AU
#define RC522_T_PRESCALER_REG   0x2BU
#define RC522_T_RELOAD_H_REG    0x2CU
#define RC522_T_RELOAD_L_REG    0x2DU
#define RC522_T_COUNTER_H_REG   0x2EU
#define RC522_T_COUNTER_L_REG   0x2FU
#define RC522_VERSION_REG       0x37U

/* MFRC522 命令与 ISO14443A 卡片命令。 */
#define RC522_PCD_IDLE          0x00U
#define RC522_PCD_TRANSCEIVE    0x0CU
#define RC522_PCD_RESET         0x0FU
#define RC522_PICC_REQA         0x26U
#define RC522_PICC_WUPA         0x52U
#define RC522_PICC_ANTICOLL1    0x93U

typedef enum
{
    RC522_OK = 0,
    RC522_NO_CARD = 1,
    RC522_ERROR = 2
} rc522_result_t;

typedef struct
{
    uint8_t command;
    uint8_t gain;
    uint8_t irq;
    uint8_t error;
    uint8_t status1;
    uint8_t status2;
    uint8_t fifo_level;
    uint8_t control;
    uint8_t coll;
    uint16_t timer_count;
    uint8_t fifo_data[8];
    uint8_t fifo_count;
} rc522_diag_t;

void rc522_init(void);
void rc522_write_reg(uint8_t addr, uint8_t value);
uint8_t rc522_read_reg(uint8_t addr);
uint8_t rc522_read_version(void);
rc522_result_t rc522_read_uid(uint8_t uid[4]);
uint8_t rc522_fifo_selftest(uint8_t data_out[8]);
void rc522_diag_request(uint8_t request_command, uint8_t rx_gain, rc522_diag_t *diag);
rc522_result_t rc522_diag_anticollision(uint8_t uid[4],
                                       uint8_t *bcc_received,
                                       uint8_t *bcc_calculated,
                                       rc522_diag_t *diag);
void rc522_rf_field_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* __RC522_H */
