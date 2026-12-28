#include "sdcard.h"
#include <stdio.h>
#include <string.h>
#include "diskio.h"
#include "ff.h"
#include "rtc_clock.h"

/*
 * TF 卡存储模块（V13.0）
 * 硬件接线（正点原子精英板板载 TF 卡槽）：
 *   PC8  = SDIO_D0
 *   PC9  = SDIO_D1
 *   PC10 = SDIO_D2
 *   PC11 = SDIO_D3
 *   PC12 = SDIO_SCK
 *   PD2  = SDIO_CMD
 * 初始化流程：SDIO 1-bit 400kHz 枚举 -> 切 4-bit -> 12MHz -> f_mount("0:",1)。
 * 注意：TF 卡需为 FAT32/FAT16/FAT12；exFAT 不被 FatFs R0.12c 支持。
 */

#define SDIO_TRANSFER_DIV 4U /* SDIO_CK = 72MHz / (4 + 2) = 12MHz */

static SD_HandleTypeDef s_sd_handle;
static FATFS s_fs;
static FIL s_file;

static uint8_t s_state = 0U;        /* 0=未初始化,1=就绪,2=无有效文件系统,3=SDIO失败,4=挂载失败 */
static uint8_t s_hw_ready = 0U;
static uint8_t s_mounted = 0U;
static uint8_t s_wide_bus = 0U;
static uint32_t s_blocks = 0U;
static uint16_t s_block_size = 0U;
static uint32_t s_card_type = 0U;
static int32_t s_last_fr = 0;
static uint32_t s_clock_div = SDIO_TRANSFER_DIV;
static uint32_t s_last_sd_err = 0U;

static char s_rx_buffer[1024];
static char s_tx_buffer[256];

void HAL_SD_MspInit(SD_HandleTypeDef *hsd)
{
    GPIO_InitTypeDef gpio = {0};

    if ((hsd == 0) || (hsd->Instance != SDIO))
    {
        return;
    }

    __HAL_RCC_SDIO_CLK_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();
    __HAL_RCC_GPIOD_CLK_ENABLE();

    /* PC8~PC12：SDIO_D0~D3 + SDIO_SCK；PD2：SDIO_CMD */
    gpio.Pin = GPIO_PIN_8 | GPIO_PIN_9 | GPIO_PIN_10 |
               GPIO_PIN_11 | GPIO_PIN_12;
    gpio.Mode = GPIO_MODE_AF_PP;
    gpio.Pull = GPIO_PULLUP;
    gpio.Speed = GPIO_SPEED_FREQ_HIGH;
    HAL_GPIO_Init(GPIOC, &gpio);

    gpio.Pin = GPIO_PIN_2;
    HAL_GPIO_Init(GPIOD, &gpio);
}

void HAL_SD_MspDeInit(SD_HandleTypeDef *hsd)
{
    if ((hsd == 0) || (hsd->Instance != SDIO))
    {
        return;
    }

    __HAL_RCC_SDIO_CLK_DISABLE();
    HAL_GPIO_DeInit(GPIOC, GPIO_PIN_8 | GPIO_PIN_9 | GPIO_PIN_10 |
                            GPIO_PIN_11 | GPIO_PIN_12);
    HAL_GPIO_DeInit(GPIOD, GPIO_PIN_2);
}

static uint8_t sd_wait_transfer(uint32_t timeout_ms)
{
    uint32_t start = HAL_GetTick();

    while ((HAL_GetTick() - start) < timeout_ms)
    {
        if (HAL_SD_GetCardState(&s_sd_handle) == HAL_SD_CARD_TRANSFER)
        {
            return 1U;
        }
    }
    return 0U;
}

/* ---------------- FatFs 底层磁盘接口 ---------------- */

DSTATUS disk_status(BYTE pdrv)
{
    if ((pdrv != 0U) || (s_hw_ready == 0U))
    {
        return STA_NOINIT | STA_NODISK;
    }
    return 0U;
}

DSTATUS disk_initialize(BYTE pdrv)
{
    if ((pdrv != 0U) || (s_hw_ready == 0U))
    {
        return STA_NOINIT | STA_NODISK;
    }
    return 0U;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, DWORD sector, UINT count)
{
    if ((pdrv != 0U) || (buff == 0) || (count == 0U))
    {
        return RES_PARERR;
    }
    if (s_hw_ready == 0U)
    {
        return RES_NOTRDY;
    }
    if (HAL_SD_ReadBlocks(&s_sd_handle, buff, (uint32_t)sector,
                          (uint32_t)count, 1000U) != HAL_OK)
    {
        s_last_sd_err = s_sd_handle.ErrorCode;
        return RES_ERROR;
    }
    if (sd_wait_transfer(500U) == 0U)
    {
        s_last_sd_err = s_sd_handle.ErrorCode;
        return RES_ERROR;
    }
    return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, DWORD sector, UINT count)
{
    if ((pdrv != 0U) || (buff == 0) || (count == 0U))
    {
        return RES_PARERR;
    }
    if (s_hw_ready == 0U)
    {
        return RES_NOTRDY;
    }
    if (HAL_SD_WriteBlocks(&s_sd_handle, (uint8_t *)buff, (uint32_t)sector,
                           (uint32_t)count, 2000U) != HAL_OK)
    {
        s_last_sd_err = s_sd_handle.ErrorCode;
        return RES_ERROR;
    }
    if (sd_wait_transfer(1000U) == 0U)
    {
        s_last_sd_err = s_sd_handle.ErrorCode;
        return RES_ERROR;
    }
    return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    if (pdrv != 0U)
    {
        return RES_PARERR;
    }
    if (s_hw_ready == 0U)
    {
        return RES_NOTRDY;
    }

    switch (cmd)
    {
    case CTRL_SYNC:
        return (sd_wait_transfer(2000U) != 0U) ? RES_OK : RES_ERROR;
    case GET_SECTOR_COUNT:
        if (buff == 0)
        {
            return RES_PARERR;
        }
        *(DWORD *)buff = (DWORD)s_blocks;
        return RES_OK;
    case GET_SECTOR_SIZE:
        if (buff == 0)
        {
            return RES_PARERR;
        }
        *(WORD *)buff = s_block_size;
        return RES_OK;
    case GET_BLOCK_SIZE:
        if (buff == 0)
        {
            return RES_PARERR;
        }
        *(DWORD *)buff = 1U;
        return RES_OK;
    default:
        return RES_PARERR;
    }
}

DWORD get_fattime(void)
{
    /* _FS_NORTC=1 时仅作占位时间：2026-12-26 12:00:00 */
    return ((DWORD)(2026U - 1980U) << 25U) |
           ((DWORD)12U << 21U) |
           ((DWORD)26U << 16U) |
           ((DWORD)12U << 11U) |
           ((DWORD)0U << 5U) |
           ((DWORD)0U >> 1U);
}

/* ---------------- 对外接口 ---------------- */

const char *sdcard_state_text(void)
{
    switch (s_state)
    {
    case 1U:
        return "READY";
    case 2U:
        return "NO_FS";
    case 3U:
        return "SDIO_FAIL";
    case 4U:
        return "MOUNT_FAIL";
    default:
        return "NOT_INIT";
    }
}

uint8_t sdcard_is_ready(void)
{
    return (s_mounted != 0U) ? 1U : 0U;
}

/* 尝试一组 SDIO 总线宽度/时钟分频并挂载 FatFs；成功返回 1。 */
static uint8_t sdcard_try_config(uint32_t wide_mode, uint32_t clock_div)
{
    HAL_SD_CardInfoTypeDef card_info;
    FRESULT fr;

    printf("SD_TRY wide=%lu div=%lu\r\n",
           (unsigned long)wide_mode,
           (unsigned long)clock_div);

    (void)memset(&s_sd_handle, 0, sizeof(s_sd_handle));
    s_sd_handle.Instance = SDIO;
    s_sd_handle.Init.ClockEdge = SDIO_CLOCK_EDGE_RISING;
    s_sd_handle.Init.ClockBypass = SDIO_CLOCK_BYPASS_DISABLE;
    s_sd_handle.Init.ClockPowerSave = SDIO_CLOCK_POWER_SAVE_DISABLE;
    s_sd_handle.Init.BusWide = SDIO_BUS_WIDE_1B;
    s_sd_handle.Init.HardwareFlowControl = SDIO_HARDWARE_FLOW_CONTROL_DISABLE;
    s_sd_handle.Init.ClockDiv = SDIO_TRANSFER_DIV;

    if (HAL_SD_Init(&s_sd_handle) != HAL_OK)
    {
        s_last_sd_err = s_sd_handle.ErrorCode;
        printf("SD_TRY_FAIL stage=INIT err=0x%08lX\r\n",
               (unsigned long)s_last_sd_err);
        return 0U;
    }

    /*
     * clock_div==0 表示保持 HAL_SD_Init 的初始化时钟（SDIO_INIT_CLK_DIV，
     * 72MHz 下约 0.6MHz），不调用 ConfigWideBusOperation，避免读 SCR 时
     * 在异常卡上卡死；1-bit 慢速但最稳，足够课程日志/备份使用。
     */
    if (clock_div != 0U)
    {
        if (HAL_SD_ConfigWideBusOperation(&s_sd_handle, wide_mode) != HAL_OK)
        {
            s_last_sd_err = s_sd_handle.ErrorCode;
            printf("SD_TRY_FAIL stage=BUS err=0x%08lX\r\n",
                   (unsigned long)s_last_sd_err);
            return 0U;
        }
    }

    if (HAL_SD_GetCardInfo(&s_sd_handle, &card_info) != HAL_OK)
    {
        s_last_sd_err = s_sd_handle.ErrorCode;
        printf("SD_TRY_FAIL stage=INFO err=0x%08lX\r\n",
               (unsigned long)s_last_sd_err);
        return 0U;
    }

    s_blocks = (uint32_t)card_info.LogBlockNbr;
    s_block_size = (uint16_t)card_info.LogBlockSize;
    s_card_type = (uint32_t)card_info.CardType;
    if (s_block_size == 0U)
    {
        s_block_size = 512U;
    }
    s_clock_div = (clock_div != 0U) ? clock_div : (uint32_t)SDIO_INIT_CLK_DIV;
    s_wide_bus = (wide_mode == SDIO_BUS_WIDE_4B) ? 4U : 1U;
    s_hw_ready = 1U;
    s_last_sd_err = 0U;

    fr = f_mount(&s_fs, "0:", 1);
    s_last_fr = (int32_t)fr;
    if (fr == FR_OK)
    {
        s_mounted = 1U;
        s_state = 1U;
        printf("SD_TRY_OK wide=%u div=%lu\r\n",
               (unsigned int)s_wide_bus,
               (unsigned long)s_clock_div);
        return 1U;
    }

    /* 读扇区成功但文件系统不是 FAT12/16/32：不用再换总线重试。 */
    if (fr == FR_NO_FILESYSTEM)
    {
        s_state = 2U;
        return 0U;
    }

    s_last_sd_err = s_sd_handle.ErrorCode;
    printf("SD_TRY_FAIL stage=MOUNT fr=%ld err=0x%08lX\r\n",
           (long)fr, (unsigned long)s_last_sd_err);
    (void)f_mount(0, "0:", 0);
    (void)HAL_SD_DeInit(&s_sd_handle);
    return 0U;
}

uint8_t sdcard_init(void)
{
    static const uint8_t s_try_wide[] = { 1U, 1U, 4U, 4U };
    static const uint8_t s_try_div[] = { 0U, 8U, 8U, 4U };
    uint8_t i;

    s_state = 0U;
    s_hw_ready = 0U;
    s_mounted = 0U;
    s_wide_bus = 0U;
    s_blocks = 0U;
    s_block_size = 0U;
    s_card_type = 0U;
    s_last_fr = 0;
    s_clock_div = SDIO_TRANSFER_DIV;
    s_last_sd_err = 0U;

    /*
     * 先试最稳的 1-bit 初始化时钟（约0.6MHz，不切宽总线），成功就直接用；
     * 若不成功再依次试 1-bit 7.2MHz、4-bit 7.2MHz、4-bit 12MHz。
     */
    for (i = 0U; i < (uint8_t)sizeof(s_try_wide); i++)
    {
        uint32_t wide_mode = (s_try_wide[i] == 4U) ? SDIO_BUS_WIDE_4B
                                                   : SDIO_BUS_WIDE_1B;
        if (sdcard_try_config(wide_mode, s_try_div[i]) != 0U)
        {
            return 1U;
        }
        if (s_state == 2U)
        {
            return 0U; /* 已识别到卡，但文件系统不支持：保留 NO_FS */
        }
    }

    s_mounted = 0U;
    s_state = (s_hw_ready != 0U) ? 4U : 3U;
    return 0U;
}

void sdcard_print_status(void)
{
    const char *type_text;

    if (s_card_type == CARD_SDHC_SDXC)
    {
        type_text = "SDHC/SDXC";
    }
    else if (s_card_type == CARD_SDSC)
    {
        type_text = "SDSC";
    }
    else if (s_card_type == CARD_SECURED)
    {
        type_text = "SECURED";
    }
    else
    {
        type_text = "UNKNOWN";
    }

    printf("SD_STATUS state=%s hw=%u mounted=%u fr=%ld "
           "blocks=%lu size_mb=%lu type=%s wide=%u div=%lu err=0x%08lX\r\n",
           sdcard_state_text(),
           (unsigned int)s_hw_ready,
           (unsigned int)s_mounted,
           (long)s_last_fr,
           (unsigned long)s_blocks,
           (unsigned long)(s_blocks / 2048U),
           type_text,
           (unsigned int)s_wide_bus,
           (unsigned long)s_clock_div,
           (unsigned long)s_last_sd_err);
}

static uint8_t sdcard_make_path(char *path, uint32_t capacity, const char *filename)
{
    int written;

    if ((path == 0) || (filename == 0) || (filename[0] == '\0'))
    {
        return 0U;
    }
    if ((filename[0] == '0') && (filename[1] == ':'))
    {
        written = snprintf(path, capacity, "%s", filename);
    }
    else
    {
        written = snprintf(path, capacity, "0:%s", filename);
    }
    if ((written <= 0) || ((uint32_t)written >= capacity))
    {
        return 0U;
    }
    return 1U;
}

uint8_t sdcard_append_line(const char *filename, const char *line)
{
    char path[24];
    UINT written = 0U;
    FRESULT fr;

    if ((s_mounted == 0U) || (line == 0))
    {
        return 0U;
    }
    if (sdcard_make_path(path, sizeof(path), filename) == 0U)
    {
        return 0U;
    }

    fr = f_open(&s_file, path, FA_OPEN_ALWAYS | FA_WRITE);
    if (fr != FR_OK)
    {
        s_last_fr = (int32_t)fr;
        return 0U;
    }
    fr = f_lseek(&s_file, f_size(&s_file));
    if (fr == FR_OK)
    {
        fr = f_write(&s_file, line, (UINT)strlen(line), &written);
        if ((fr == FR_OK) && (written != (UINT)strlen(line)))
        {
            /* FatFs 在卡满等情况下仍可能返回 FR_OK，但写入字节数不足。 */
            fr = FR_DISK_ERR;
        }
    }
    if (fr == FR_OK)
    {
        UINT crlf_written = 0U;
        fr = f_write(&s_file, "\r\n", 2U, &crlf_written);
        if ((fr == FR_OK) && (crlf_written != 2U))
        {
            fr = FR_DISK_ERR;
        }
    }
    (void)f_close(&s_file);
    if (fr != FR_OK)
    {
        s_last_fr = (int32_t)fr;
        return 0U;
    }
    return 1U;
}

uint8_t sdcard_write_text(const char *filename, const char *text)
{
    char path[24];
    UINT written = 0U;
    FRESULT fr;

    if ((s_mounted == 0U) || (text == 0))
    {
        return 0U;
    }
    if (sdcard_make_path(path, sizeof(path), filename) == 0U)
    {
        return 0U;
    }

    fr = f_open(&s_file, path, FA_CREATE_ALWAYS | FA_WRITE);
    if (fr != FR_OK)
    {
        s_last_fr = (int32_t)fr;
        return 0U;
    }
    fr = f_write(&s_file, text, (UINT)strlen(text), &written);
    (void)f_close(&s_file);
    if (fr != FR_OK)
    {
        s_last_fr = (int32_t)fr;
        return 0U;
    }
    return (written == (UINT)strlen(text)) ? 1U : 0U;
}

uint8_t sdcard_read_text(const char *filename,
                         char *buffer,
                         uint32_t capacity,
                         uint32_t *read_len)
{
    char path[24];
    UINT got = 0U;
    FRESULT fr;
    uint32_t limit;

    if (read_len != 0)
    {
        *read_len = 0U;
    }
    if ((s_mounted == 0U) || (buffer == 0) || (capacity < 2U))
    {
        return 0U;
    }
    if (sdcard_make_path(path, sizeof(path), filename) == 0U)
    {
        return 0U;
    }

    fr = f_open(&s_file, path, FA_READ | FA_OPEN_EXISTING);
    if (fr != FR_OK)
    {
        s_last_fr = (int32_t)fr;
        return 0U;
    }
    limit = capacity - 1U;
    if (limit > 0x7FFFFFFFU)
    {
        limit = 0x7FFFFFFFU;
    }
    fr = f_read(&s_file, buffer, (UINT)limit, &got);
    (void)f_close(&s_file);
    if (fr != FR_OK)
    {
        s_last_fr = (int32_t)fr;
        buffer[0] = '\0';
        return 0U;
    }
    buffer[got] = '\0';
    if (read_len != 0)
    {
        *read_len = (uint32_t)got;
    }
    return 1U;
}

void sdcard_list_files(void)
{
    DIR dir;
    FILINFO fno;
    FRESULT fr;

    if (s_mounted == 0U)
    {
        printf("SD_LIST_FAIL state=%s\r\n", sdcard_state_text());
        return;
    }

    fr = f_opendir(&dir, "0:");
    if (fr != FR_OK)
    {
        s_last_fr = (int32_t)fr;
        printf("SD_LIST_FAIL fr=%ld\r\n", (long)fr);
        return;
    }

    printf("SD_LIST_BEGIN\r\n");
    for (;;)
    {
        fr = f_readdir(&dir, &fno);
        if ((fr != FR_OK) || (fno.fname[0] == '\0'))
        {
            break;
        }
        printf("SD_FILE name=%s size=%lu\r\n",
               fno.fname,
               (unsigned long)fno.fsize);
    }
    (void)f_closedir(&dir);
    printf("SD_LIST_END\r\n");
}

uint8_t sdcard_selftest(void)
{
    uint32_t epoch = rtc_clock_now();
    int written;

    if (s_mounted == 0U)
    {
        return 0U;
    }

    written = snprintf(s_tx_buffer, sizeof(s_tx_buffer),
                       "SD_TEST epoch=%lu size_mb=%lu",
                       (unsigned long)epoch,
                       (unsigned long)(s_blocks / 2048U));
    if (written <= 0)
    {
        return 0U;
    }

    if (sdcard_write_text("SDTEST.TXT", s_tx_buffer) == 0U)
    {
        return 0U;
    }
    if (sdcard_read_text("SDTEST.TXT", s_rx_buffer,
                         sizeof(s_rx_buffer), 0) == 0U)
    {
        return 0U;
    }
    if (strcmp(s_rx_buffer, s_tx_buffer) != 0)
    {
        return 0U;
    }
    (void)sdcard_append_line("LIBLOG.TXT", s_tx_buffer);
    return 1U;
}