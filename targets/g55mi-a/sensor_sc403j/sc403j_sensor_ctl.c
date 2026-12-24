/*
 * sc403j_sensor_ctl.c - Clean-room SmartSens SC403J I2C control for OpenIPC GK7205V300
 *
 * Register values verified directly against Huawei G55MI-A stock firmware
 * (2560x1440 @ 25fps, RAW10, 2-lane MIPI CSI-2, 27 MHz input clock, I2C0 8-bit 0x60).
 */

#include <fcntl.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "comm_video.h"
#include "i2c.h"
#include "sns_ctrl.h"

const unsigned char smartsens_i2c_addr = 0x60; /* 7-bit I2C address 0x30 */
const unsigned int smartsens_addr_byte = 2;
const unsigned int smartsens_data_byte = 1;
static int g_fd[ISP_MAX_PIPE_NUM] = {[0 ...(ISP_MAX_PIPE_NUM - 1)] = -1};

extern ISP_SNS_STATE_S *g_pastSc403j[ISP_MAX_PIPE_NUM];
extern ISP_SNS_COMMBUS_U g_aunSc403jBusInfo[];

#define SC403J_4M_2560x1440_10BIT_LINEAR25_MODE (0)

static void delay_ms(int ms)
{
    usleep((useconds_t)ms * 1000U);
}

int sc403j_i2c_init(VI_PIPE ViPipe)
{
    char acDevFile[16] = {0};
    GK_U8 u8DevNum;

    if (g_fd[ViPipe] >= 0) {
        return GK_SUCCESS;
    }

    u8DevNum = (GK_U8)g_aunSc403jBusInfo[ViPipe].s8I2cDev;
    snprintf(acDevFile, sizeof(acDevFile), "/dev/i2c-%u", u8DevNum);

    g_fd[ViPipe] = open(acDevFile, O_RDWR, S_IRUSR | S_IWUSR);
    if (g_fd[ViPipe] < 0) {
        ISP_TRACE(MODULE_DBG_ERR, "Open %s error!\n", acDevFile);
        return GK_FAILURE;
    }

    if (ioctl(g_fd[ViPipe], I2C_SLAVE_FORCE, (smartsens_i2c_addr >> 1)) < 0) {
        ISP_TRACE(MODULE_DBG_ERR, "I2C_SLAVE_FORCE error!\n");
        close(g_fd[ViPipe]);
        g_fd[ViPipe] = -1;
        return GK_FAILURE;
    }

    return GK_SUCCESS;
}

int sc403j_i2c_exit(VI_PIPE ViPipe)
{
    if (g_fd[ViPipe] >= 0) {
        close(g_fd[ViPipe]);
        g_fd[ViPipe] = -1;
        return GK_SUCCESS;
    }
    return GK_FAILURE;
}

int sc403j_read_register(VI_PIPE ViPipe, int addr)
{
    int idx = 0;
    int ret;
    char buf[8];

    if (g_fd[ViPipe] < 0) {
        return GK_FAILURE;
    }

    buf[idx++] = (char)((addr >> 8) & 0xff);
    buf[idx++] = (char)(addr & 0xff);

    ret = write(g_fd[ViPipe], buf, smartsens_addr_byte);
    if (ret < 0) {
        ISP_TRACE(MODULE_DBG_ERR, "I2C_READ write addr error!\n");
        return GK_FAILURE;
    }

    ret = read(g_fd[ViPipe], buf, smartsens_data_byte);
    if (ret < 0) {
        ISP_TRACE(MODULE_DBG_ERR, "I2C_READ read data error!\n");
        return GK_FAILURE;
    }

    return (int)(unsigned char)buf[0];
}

int sc403j_write_register(VI_PIPE ViPipe, int addr, int data)
{
    int idx = 0;
    int ret;
    char buf[8];

    if (g_fd[ViPipe] < 0) {
        return GK_SUCCESS;
    }

    buf[idx++] = (char)((addr >> 8) & 0xff);
    buf[idx++] = (char)(addr & 0xff);
    buf[idx++] = (char)(data & 0xff);

    ret = write(g_fd[ViPipe], buf, (size_t)(smartsens_addr_byte + smartsens_data_byte));
    if (ret < 0) {
        ISP_TRACE(MODULE_DBG_ERR, "I2C_WRITE error!\n");
        return GK_FAILURE;
    }

    return GK_SUCCESS;
}

void sc403j_mirror_flip(VI_PIPE ViPipe, ISP_SNS_MIRRORFLIP_TYPE_E eSnsMirrorFlip)
{
    switch (eSnsMirrorFlip) {
    default:
    case ISP_SNS_NORMAL:
        sc403j_write_register(ViPipe, 0x3221, 0x00);
        break;
    case ISP_SNS_MIRROR:
        sc403j_write_register(ViPipe, 0x3221, 0x06);
        break;
    case ISP_SNS_FLIP:
        sc403j_write_register(ViPipe, 0x3221, 0x60);
        break;
    case ISP_SNS_MIRROR_FLIP:
        sc403j_write_register(ViPipe, 0x3221, 0x66);
        break;
    }
}

void sc403j_standby(VI_PIPE ViPipe)
{
    sc403j_write_register(ViPipe, 0x0100, 0x00);
}

void sc403j_restart(VI_PIPE ViPipe)
{
    sc403j_write_register(ViPipe, 0x0100, 0x01);
}

typedef struct {
    GK_U16 reg;
    GK_U8 val;
} sc403j_reg_t;

static const sc403j_reg_t g_sc403j_4m_25fps_regs[] = {
    {0x0103, 0x01},
    {0x36e9, 0x80},
    {0x37f9, 0x80},
    {0x301f, 0x01},
    {0x30b8, 0x44},
    {0x320c, 0x0a},
    {0x320d, 0xf0},
    {0x320e, 0x07},
    {0x320f, 0x08},
    {0x3253, 0x10},
    {0x3301, 0x0a},
    {0x3302, 0xff},
    {0x3305, 0x00},
    {0x3306, 0x90},
    {0x3308, 0x08},
    {0x330a, 0x01},
    {0x330b, 0xb0},
    {0x330d, 0xf0},
    {0x3314, 0x14},
    {0x3333, 0x00},
    {0x335e, 0x06},
    {0x335f, 0x0a},
    {0x3364, 0x5e},
    {0x337d, 0x0e},
    {0x338f, 0x20},
    {0x3390, 0x08},
    {0x3391, 0x09},
    {0x3392, 0x0f},
    {0x3393, 0x18},
    {0x3394, 0x60},
    {0x3395, 0xff},
    {0x3396, 0x08},
    {0x3397, 0x09},
    {0x3398, 0x0f},
    {0x3399, 0x0a},
    {0x339a, 0x18},
    {0x339b, 0x60},
    {0x339c, 0xff},
    {0x33a2, 0x04},
    {0x33ad, 0x0c},
    {0x33b2, 0x40},
    {0x33b3, 0x30},
    {0x33f8, 0x00},
    {0x33f9, 0xb0},
    {0x33fa, 0x00},
    {0x33fb, 0xf8},
    {0x33fc, 0x09},
    {0x33fd, 0x1f},
    {0x349f, 0x03},
    {0x34a6, 0x09},
    {0x34a7, 0x1f},
    {0x34a8, 0x28},
    {0x34a9, 0x28},
    {0x34aa, 0x01},
    {0x34ab, 0xe0},
    {0x34ac, 0x02},
    {0x34ad, 0x28},
    {0x34f8, 0x1f},
    {0x34f9, 0x20},
    {0x3630, 0xc0},
    {0x3631, 0x84},
    {0x3632, 0x54},
    {0x3633, 0x44},
    {0x3637, 0x49},
    {0x363f, 0xc0},
    {0x3641, 0x28},
    {0x3670, 0x56},
    {0x3674, 0xb0},
    {0x3675, 0xa0},
    {0x3676, 0xa0},
    {0x3677, 0x84},
    {0x3678, 0x88},
    {0x3679, 0x8d},
    {0x367c, 0x09},
    {0x367d, 0x0b},
    {0x367e, 0x08},
    {0x367f, 0x0f},
    {0x3696, 0x24},
    {0x3697, 0x34},
    {0x3698, 0x34},
    {0x36a0, 0x0f},
    {0x36a1, 0x1f},
    {0x36b0, 0x81},
    {0x36b1, 0x83},
    {0x36b2, 0x85},
    {0x36b3, 0x8b},
    {0x36b4, 0x09},
    {0x36b5, 0x0b},
    {0x36b6, 0x0f},
    {0x370f, 0x01},
    {0x3722, 0x09},
    {0x3724, 0x21},
    {0x3771, 0x09},
    {0x3772, 0x05},
    {0x3773, 0x05},
    {0x377a, 0x0f},
    {0x377b, 0x1f},
    {0x3905, 0x8c},
    {0x391d, 0x02},
    {0x391f, 0x49},
    {0x3926, 0x21},
    {0x3933, 0x80},
    {0x3934, 0x03},
    {0x3937, 0x7b},
    {0x3939, 0x00},
    {0x393a, 0x00},
    {0x39dc, 0x02},
    {0x3e00, 0x00},
    {0x3e01, 0x5d},
    {0x3e02, 0x40},
    {0x440e, 0x02},
    {0x4509, 0x28},
    {0x450d, 0x32},
    {0x5000, 0x06},
    {0x578d, 0x40},
    {0x5799, 0x46},
    {0x579a, 0x77},
    {0x57d9, 0x46},
    {0x57da, 0x77},
    {0x5ae0, 0xfe},
    {0x5ae1, 0x40},
    {0x5ae2, 0x38},
    {0x5ae3, 0x30},
    {0x5ae4, 0x28},
    {0x5ae5, 0x38},
    {0x5ae6, 0x30},
    {0x5ae7, 0x28},
    {0x5ae8, 0x3f},
    {0x5ae9, 0x34},
    {0x5aea, 0x2c},
    {0x5aeb, 0x3f},
    {0x5aec, 0x34},
    {0x5aed, 0x2c},
    {0x36e9, 0x44},
    {0x37f9, 0x44},
    {0x0100, 0x01},
};

static void sc403j_linear_4m_25fps_init(VI_PIPE ViPipe)
{
    size_t i;
    size_t count = sizeof(g_sc403j_4m_25fps_regs) / sizeof(g_sc403j_4m_25fps_regs[0]);

    for (i = 0; i < count; i++) {
        sc403j_write_register(ViPipe, g_sc403j_4m_25fps_regs[i].reg, g_sc403j_4m_25fps_regs[i].val);
        if (i == 0) {
            delay_ms(10);
        }
    }
    delay_ms(10);
    printf("=== SC403J 2560x1440@25fps 10bit 2-lane MIPI linear init OK ===\n");
}

void sc403j_init(VI_PIPE ViPipe)
{
    if (g_pastSc403j[ViPipe]->bInit == GK_FALSE) {
        if (sc403j_i2c_init(ViPipe) != GK_SUCCESS) {
            return;
        }
    }

    switch (g_pastSc403j[ViPipe]->u8ImgMode) {
    case SC403J_4M_2560x1440_10BIT_LINEAR25_MODE:
        sc403j_linear_4m_25fps_init(ViPipe);
        break;
    default:
        ISP_TRACE(MODULE_DBG_ERR, "SC403J not support mode %u!\n", g_pastSc403j[ViPipe]->u8ImgMode);
        return;
    }

    g_pastSc403j[ViPipe]->bInit = GK_TRUE;
}

void sc403j_exit(VI_PIPE ViPipe)
{
    sc403j_i2c_exit(ViPipe);
}
