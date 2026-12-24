/*
 * sc403j_cmos.c - Clean-room SmartSens SC403J CMOS/AE/AWB driver for OpenIPC GK7205V300
 *
 * Sensor parameters verified against Huawei G55MI-A (2560x1440 @ 25fps, RAW10,
 * 2-lane MIPI CSI-2, 27 MHz input clock, I2C0 8-bit 0x60 / 7-bit 0x30):
 *   - SC403J_ID         : 403 (0x193)
 *   - VMAX @ 25fps      : 1800 (0x0708), HTS = 2800 (0x0af0) -> 45000 lines/s
 *   - EXP_OFFSET        : 10 lines (min 2, max VMAX - 10), FULL_LINES_MAX = 0x3FFF
 *   - Black level (12b) : 0x100 (256)
 *   - Analog gain (0x3E09), Digital gain (0x3E06/0x3E07), VMAX (0x320E/0x320F)
 */

#ifndef __SC403J_CMOS_H_
#define __SC403J_CMOS_H_

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comm_isp.h"
#include "comm_sns.h"
#include "comm_video.h"
#include "gk_api_ae.h"
#include "gk_api_awb.h"
#include "gk_api_isp.h"
#include "hicompat.h"
#include "sc403j_cmos_ex.h"
#include "sns_ctrl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SC403J_ID 403

#define HIGH_8BITS(x)   (((x) & 0xFF00U) >> 8)
#define LOW_8BITS(x)    ((x) & 0x00FFU)
#define LOWER_4BITS(x)  (((x) & 0x000FU) << 4)
#define HIGHER_4BITS(x) (((x) & 0xF000U) >> 12)
#define HIGHER_8BITS(x) (((x) & 0x0FF0U) >> 4)

#ifndef MAX
#define MAX(a, b) (((a) < (b)) ? (b) : (a))
#endif

#ifndef MIN
#define MIN(a, b) (((a) > (b)) ? (b) : (a))
#endif

#define SC403J_EXP_H_ADDR    (0x3E00)
#define SC403J_EXP_M_ADDR    (0x3E01)
#define SC403J_EXP_L_ADDR    (0x3E02)
#define SC403J_AGAIN_L_ADDR  (0x3E09)
#define SC403J_DGAIN_H_ADDR  (0x3E06)
#define SC403J_DGAIN_L_ADDR  (0x3E07)
#define SC403J_VMAX_H_ADDR   (0x320E)
#define SC403J_VMAX_L_ADDR   (0x320F)

#define SC403J_FULL_LINES_MAX        (0x3FFFU)
#define SC403J_VMAX_4M_25FPS_LINEAR  (1800U)
#define SC403J_FRAME_RATE_MIN        SC403J_FULL_LINES_MAX
#define EXP_OFFSET                   (10U)
#define SC403J_MIN_EXPOSURE_LINES    (2U)

#define SC403J_SENSOR_4M_25FPS_LINEAR_MODE (0U)
#define SC403J_RES_IS_4M(w, h) ((w) <= 2560U && (h) <= 1440U)

#define SC403J_SENSOR_GET_CTX(dev, pstCtx)   ((pstCtx) = g_pastSc403j[(dev)])
#define SC403J_SENSOR_SET_CTX(dev, pstCtx)   (g_pastSc403j[(dev)] = (pstCtx))
#define SC403J_SENSOR_RESET_CTX(dev)         (g_pastSc403j[(dev)] = GK_NULL)

ISP_SNS_STATE_S *g_pastSc403j[ISP_MAX_PIPE_NUM] = {GK_NULL};

ISP_SNS_COMMBUS_U g_aunSc403jBusInfo[ISP_MAX_PIPE_NUM] = {
    [0] = {.s8I2cDev = 0},
    [1 ...(ISP_MAX_PIPE_NUM - 1)] = {.s8I2cDev = -1}
};

static ISP_FSWDR_MODE_E genFSWDRMode[ISP_MAX_PIPE_NUM] = {
    [0 ...(ISP_MAX_PIPE_NUM - 1)] = ISP_FSWDR_NORMAL_MODE
};

static GK_U32 gu32MaxTimeGetCnt[ISP_MAX_PIPE_NUM] = {0};
static GK_U32 g_au32InitExposure[ISP_MAX_PIPE_NUM] = {0};
static GK_U32 g_au32LinesPer500ms[ISP_MAX_PIPE_NUM] = {0};

static GK_U16 g_au16InitWBGain[ISP_MAX_PIPE_NUM][3] = {{0}};
static GK_U16 g_au16SampleRgain[ISP_MAX_PIPE_NUM] = {0};
static GK_U16 g_au16SampleBgain[ISP_MAX_PIPE_NUM] = {0};

extern const unsigned char smartsens_i2c_addr;
extern const unsigned int smartsens_addr_byte;
extern const unsigned int smartsens_data_byte;

extern void sc403j_init(VI_PIPE ViPipe);
extern void sc403j_exit(VI_PIPE ViPipe);
extern void sc403j_standby(VI_PIPE ViPipe);
extern void sc403j_restart(VI_PIPE ViPipe);
extern void sc403j_mirror_flip(VI_PIPE ViPipe, ISP_SNS_MIRRORFLIP_TYPE_E eSnsMirrorFlip);
extern int sc403j_write_register(VI_PIPE ViPipe, int addr, int data);
extern int sc403j_read_register(VI_PIPE ViPipe, int addr);

static GK_U16 dgain_realgain_to_sensorgain(GK_FLOAT gain_real)
{
    GK_U32 u32Dgain;
    GK_U8 dCoarseGain;
    GK_U8 dFineGain;
    GK_U8 u8Reg0x3e06 = 0;

    if (gain_real < 1.0f) {
        gain_real = 1.0f;
    }

    u32Dgain = (GK_U32)(gain_real * 128.0f + 0.5f);
    for (dCoarseGain = 1; dCoarseGain <= 16; dCoarseGain = (GK_U8)(dCoarseGain * 2)) {
        if (u32Dgain < (GK_U32)(128U * 2U * dCoarseGain)) {
            break;
        }
    }
    if (dCoarseGain > 16) {
        dCoarseGain = 16;
    }

    dFineGain = (GK_U8)MIN(u32Dgain / dCoarseGain, 255U);

    for (; dCoarseGain >= 2; dCoarseGain = (GK_U8)(dCoarseGain / 2)) {
        u8Reg0x3e06 = (GK_U8)((u8Reg0x3e06 << 1) | 0x01U);
    }

    return (GK_U16)(((GK_U16)u8Reg0x3e06 << 8) | dFineGain);
}

static GK_S32 cmos_get_ae_default(VI_PIPE ViPipe, AE_SENSOR_DEFAULT_S *pstAeSnsDft)
{
    ISP_SNS_STATE_S *pstSnsState = GK_NULL;

    CMOS_CHECK_POINTER(pstAeSnsDft);
    SC403J_SENSOR_GET_CTX(ViPipe, pstSnsState);
    CMOS_CHECK_POINTER(pstSnsState);

    memset(&pstAeSnsDft->stAERouteAttr, 0, sizeof(ISP_AE_ROUTE_S));

    pstAeSnsDft->u32FullLinesStd = pstSnsState->u32FLStd;
    pstAeSnsDft->u32FlickerFreq = 50 * 256;
    pstAeSnsDft->u32FullLinesMax = SC403J_FULL_LINES_MAX;

    pstAeSnsDft->stIntTimeAccu.enAccuType = AE_ACCURACY_LINEAR;
    pstAeSnsDft->stIntTimeAccu.f32Accuracy = 1;
    pstAeSnsDft->stIntTimeAccu.f32Offset = 0;

    pstAeSnsDft->stAgainAccu.enAccuType = AE_ACCURACY_LINEAR;
    pstAeSnsDft->stAgainAccu.f32Accuracy = 0.0078125f; /* 1 / 128 */

    pstAeSnsDft->stDgainAccu.enAccuType = AE_ACCURACY_LINEAR;
    pstAeSnsDft->stDgainAccu.f32Accuracy = 0.0078125f; /* 1 / 128 */

    pstAeSnsDft->u32ISPDgainShift = 8;
    pstAeSnsDft->u32MinISPDgainTarget = 1U << pstAeSnsDft->u32ISPDgainShift;
    pstAeSnsDft->u32MaxISPDgainTarget = 4U << pstAeSnsDft->u32ISPDgainShift;

    pstAeSnsDft->enMaxIrisFNO = ISP_IRIS_F_NO_1_0;
    pstAeSnsDft->enMinIrisFNO = ISP_IRIS_F_NO_32_0;

    pstAeSnsDft->bAERouteExValid = GK_FALSE;
    pstAeSnsDft->stAERouteAttr.u32TotalNum = 0;
    pstAeSnsDft->stAERouteAttrEx.u32TotalNum = 0;

    if (g_au32LinesPer500ms[ViPipe] == 0) {
        pstAeSnsDft->u32LinesPer500ms = (pstSnsState->u32FLStd * 25U) / 2U; /* 22500 @ 25fps */
    } else {
        pstAeSnsDft->u32LinesPer500ms = g_au32LinesPer500ms[ViPipe];
    }

    switch (pstSnsState->enWDRMode) {
    default:
    case WDR_MODE_NONE:
        pstAeSnsDft->au8HistThresh[0] = 0x0D;
        pstAeSnsDft->au8HistThresh[1] = 0x28;
        pstAeSnsDft->au8HistThresh[2] = 0x60;
        pstAeSnsDft->au8HistThresh[3] = 0x80;

        pstAeSnsDft->u32MaxAgain = 6226; /* 32 * 128 * 1.52 */
        pstAeSnsDft->u32MinAgain = 0x80;
        pstAeSnsDft->u32MaxAgainTarget = pstAeSnsDft->u32MaxAgain;
        pstAeSnsDft->u32MinAgainTarget = pstAeSnsDft->u32MinAgain;

        pstAeSnsDft->u32MaxDgain = 508; /* 3.969 * 128 */
        pstAeSnsDft->u32MinDgain = 0x80;
        pstAeSnsDft->u32MaxDgainTarget = pstAeSnsDft->u32MaxDgain;
        pstAeSnsDft->u32MinDgainTarget = pstAeSnsDft->u32MinDgain;

        pstAeSnsDft->u8AeCompensation = 0x40;
        pstAeSnsDft->enAeExpMode = AE_EXP_HIGHLIGHT_PRIOR;

        pstAeSnsDft->u32InitExposure =
            g_au32InitExposure[ViPipe] ? g_au32InitExposure[ViPipe] : 148859U;

        pstAeSnsDft->u32MaxIntTime = pstSnsState->u32FLStd - EXP_OFFSET;
        pstAeSnsDft->u32MinIntTime = SC403J_MIN_EXPOSURE_LINES;
        pstAeSnsDft->u32MaxIntTimeTarget = 65535;
        pstAeSnsDft->u32MinIntTimeTarget = SC403J_MIN_EXPOSURE_LINES;
        break;
    }

    return GK_SUCCESS;
}

static GK_VOID cmos_fps_set(VI_PIPE ViPipe, GK_FLOAT f32Fps, AE_SENSOR_DEFAULT_S *pstAeSnsDft)
{
    GK_U32 u32VMAX = SC403J_VMAX_4M_25FPS_LINEAR;
    ISP_SNS_STATE_S *pstSnsState = GK_NULL;

    CMOS_CHECK_POINTER_VOID(pstAeSnsDft);
    SC403J_SENSOR_GET_CTX(ViPipe, pstSnsState);
    CMOS_CHECK_POINTER_VOID(pstSnsState);

    switch (pstSnsState->u8ImgMode) {
    case SC403J_SENSOR_4M_25FPS_LINEAR_MODE:
        if ((f32Fps <= 25.5f) && (f32Fps >= 4.0f)) {
            u32VMAX = (GK_U32)((SC403J_VMAX_4M_25FPS_LINEAR * 25.0f) / DIV_0_TO_1_FLOAT(f32Fps));
        } else {
            ISP_TRACE(MODULE_DBG_ERR, "Not support Fps: %f\n", f32Fps);
            return;
        }
        break;
    default:
        break;
    }

    if (u32VMAX > SC403J_FULL_LINES_MAX) {
        u32VMAX = SC403J_FULL_LINES_MAX;
    }

    pstSnsState->astRegsInfo[0].astI2cData[6].u32Data = HIGH_8BITS(u32VMAX);
    pstSnsState->astRegsInfo[0].astI2cData[7].u32Data = LOW_8BITS(u32VMAX);

    pstSnsState->u32FLStd = u32VMAX;
    pstAeSnsDft->f32Fps = f32Fps;
    pstAeSnsDft->u32FullLinesStd = pstSnsState->u32FLStd;
    pstAeSnsDft->u32MaxIntTime = pstSnsState->u32FLStd - EXP_OFFSET;
    pstSnsState->au32FL[0] = pstSnsState->u32FLStd;
    pstAeSnsDft->u32FullLines = pstSnsState->au32FL[0];
}

static GK_VOID cmos_slow_framerate_set(VI_PIPE ViPipe, GK_U32 u32FullLines, AE_SENSOR_DEFAULT_S *pstAeSnsDft)
{
    ISP_SNS_STATE_S *pstSnsState = GK_NULL;

    CMOS_CHECK_POINTER_VOID(pstAeSnsDft);
    SC403J_SENSOR_GET_CTX(ViPipe, pstSnsState);
    CMOS_CHECK_POINTER_VOID(pstSnsState);

    if (u32FullLines > SC403J_FRAME_RATE_MIN) {
        u32FullLines = SC403J_FRAME_RATE_MIN;
    }
    if (u32FullLines < SC403J_VMAX_4M_25FPS_LINEAR) {
        u32FullLines = SC403J_VMAX_4M_25FPS_LINEAR;
    }

    pstSnsState->au32FL[0] = u32FullLines;
    pstSnsState->astRegsInfo[0].astI2cData[6].u32Data = HIGH_8BITS(u32FullLines);
    pstSnsState->astRegsInfo[0].astI2cData[7].u32Data = LOW_8BITS(u32FullLines);

    pstAeSnsDft->u32FullLines = pstSnsState->au32FL[0];
    pstAeSnsDft->u32MaxIntTime = pstSnsState->au32FL[0] - EXP_OFFSET;
}

static GK_VOID cmos_inttime_update(VI_PIPE ViPipe, GK_U32 u32IntTime)
{
    GK_U32 u32Val;
    GK_U32 u32MaxInt;
    ISP_SNS_STATE_S *pstSnsState = GK_NULL;

    SC403J_SENSOR_GET_CTX(ViPipe, pstSnsState);
    CMOS_CHECK_POINTER_VOID(pstSnsState);

    u32MaxInt = (pstSnsState->au32FL[0] > EXP_OFFSET)
        ? (pstSnsState->au32FL[0] - EXP_OFFSET)
        : (SC403J_FULL_LINES_MAX - EXP_OFFSET);

    u32Val = u32IntTime;
    if (u32Val < SC403J_MIN_EXPOSURE_LINES) {
        u32Val = SC403J_MIN_EXPOSURE_LINES;
    }
    if (u32Val > u32MaxInt) {
        u32Val = u32MaxInt;
    }

    pstSnsState->astRegsInfo[0].astI2cData[0].u32Data = HIGHER_4BITS(u32Val);
    pstSnsState->astRegsInfo[0].astI2cData[1].u32Data = HIGHER_8BITS(u32Val);
    pstSnsState->astRegsInfo[0].astI2cData[2].u32Data = LOWER_4BITS(u32Val);
}

static const GK_U16 u16AgainTab[64] = {
    1024, 1088, 1152, 1216, 1280, 1344, 1408, 1472, 1536, 1600, 1664, 1728, 1792, 1856,
    1920, 1984, 2048, 2176, 2304, 2432, 2560, 2688, 2816, 2944, 3072, 3200, 3328, 3456,
    3584, 3712, 3840, 3968, 4096, 4352, 4608, 4864, 5120, 5376, 5632, 5888, 6144, 6400,
    6656, 6912, 7168, 7424, 7680, 7936, 8192, 8704, 9216, 9728, 10240, 10752, 11264,
    11776, 12288, 12800, 13312, 13824, 14336, 14848, 15360, 15872
};

static GK_VOID cmos_again_calc_table(VI_PIPE ViPipe, GK_U32 *pu32AgainLin, GK_U32 *pu32AgainDb)
{
    int again;
    int i;
    const GK_U8 againmax = 63;

    (void)ViPipe;
    CMOS_CHECK_POINTER_VOID(pu32AgainLin);
    CMOS_CHECK_POINTER_VOID(pu32AgainDb);

    again = (int)(*pu32AgainLin);
    if (again >= u16AgainTab[againmax]) {
        *pu32AgainDb = againmax;
    } else {
        *pu32AgainDb = 0;
        for (i = 1; i <= againmax; i++) {
            if (again < u16AgainTab[i]) {
                *pu32AgainDb = (GK_U32)(i - 1);
                break;
            }
        }
    }
    *pu32AgainLin = u16AgainTab[*pu32AgainDb];
}

static GK_VOID cmos_dgain_calc_table(VI_PIPE ViPipe, GK_U32 *pu32DgainLin, GK_U32 *pu32DgainDb)
{
    (void)ViPipe;
    CMOS_CHECK_POINTER_VOID(pu32DgainLin);
    CMOS_CHECK_POINTER_VOID(pu32DgainDb);

    *pu32DgainDb = *pu32DgainLin / 1024U;
    if (*pu32DgainDb == 0U) {
        *pu32DgainDb = 1U;
    } else if (*pu32DgainDb == 3U) {
        *pu32DgainDb = 2U;
    } else if (*pu32DgainDb >= 4U && *pu32DgainDb < 8U) {
        *pu32DgainDb = 4U;
    } else if (*pu32DgainDb >= 8U) {
        *pu32DgainDb = 8U;
    }

    *pu32DgainLin = (*pu32DgainDb) * 1024U;
}

static const GK_FLOAT s_again_real_cal[7] = {
    128.0f,
    194.56f,
    194.56f * 2.0f,
    194.56f * 4.0f,
    194.56f * 8.0f,
    194.56f * 16.0f,
    194.56f * 32.0f,
};

static const GK_U8 s_again_reg_val[7] = {
    0x00, 0x40, 0x48, 0x49, 0x4B, 0x4F, 0x5F
};

static GK_VOID cmos_gains_update(VI_PIPE ViPipe, GK_U32 u32Again, GK_U32 u32Dgain)
{
    ISP_SNS_STATE_S *pstSnsState = GK_NULL;
    GK_U16 u16Dgain;
    GK_U8 u8AgainReg;
    GK_FLOAT f_Dgain;
    int idx;

    SC403J_SENSOR_GET_CTX(ViPipe, pstSnsState);
    CMOS_CHECK_POINTER_VOID(pstSnsState);

    for (idx = 6; idx > 0; idx--) {
        if ((GK_FLOAT)u32Again >= s_again_real_cal[idx]) {
            break;
        }
    }

    u8AgainReg = s_again_reg_val[idx];
    f_Dgain = ((GK_FLOAT)u32Again / s_again_real_cal[idx]) * ((GK_FLOAT)u32Dgain / 128.0f);
    u16Dgain = dgain_realgain_to_sensorgain(f_Dgain);

    pstSnsState->astRegsInfo[0].astI2cData[3].u32Data = u8AgainReg;
    pstSnsState->astRegsInfo[0].astI2cData[4].u32Data = HIGH_8BITS(u16Dgain);
    pstSnsState->astRegsInfo[0].astI2cData[5].u32Data = LOW_8BITS(u16Dgain);
}

static GK_VOID cmos_get_inttime_max(VI_PIPE ViPipe, GK_U16 u16ManRatioEnable, GK_U32 *au32Ratio,
                                    GK_U32 *au32IntTimeMax, GK_U32 *au32IntTimeMin, GK_U32 *pu32LFMaxIntTime)
{
    (void)ViPipe;
    (void)u16ManRatioEnable;
    (void)au32Ratio;
    (void)au32IntTimeMax;
    (void)au32IntTimeMin;
    (void)pu32LFMaxIntTime;
}

static GK_VOID cmos_ae_fswdr_attr_set(VI_PIPE ViPipe, AE_FSWDR_ATTR_S *pstAeFSWDRAttr)
{
    CMOS_CHECK_POINTER_VOID(pstAeFSWDRAttr);
    genFSWDRMode[ViPipe] = pstAeFSWDRAttr->enFSWDRMode;
    gu32MaxTimeGetCnt[ViPipe] = 0;
}

static GK_S32 cmos_init_ae_exp_function(AE_SENSOR_EXP_FUNC_S *pstExpFuncs)
{
    CMOS_CHECK_POINTER(pstExpFuncs);

    memset(pstExpFuncs, 0, sizeof(AE_SENSOR_EXP_FUNC_S));
    pstExpFuncs->pfn_cmos_get_ae_default     = cmos_get_ae_default;
    pstExpFuncs->pfn_cmos_fps_set            = cmos_fps_set;
    pstExpFuncs->pfn_cmos_slow_framerate_set = cmos_slow_framerate_set;
    pstExpFuncs->pfn_cmos_inttime_update     = cmos_inttime_update;
    pstExpFuncs->pfn_cmos_gains_update       = cmos_gains_update;
    pstExpFuncs->pfn_cmos_again_calc_table   = cmos_again_calc_table;
    pstExpFuncs->pfn_cmos_dgain_calc_table   = cmos_dgain_calc_table;
    pstExpFuncs->pfn_cmos_get_inttime_max    = cmos_get_inttime_max;
    pstExpFuncs->pfn_cmos_ae_fswdr_attr_set  = cmos_ae_fswdr_attr_set;

    return GK_SUCCESS;
}

#define GOLDEN_RGAIN 0
#define GOLDEN_BGAIN 0

static GK_S32 cmos_get_awb_default(VI_PIPE ViPipe, AWB_SENSOR_DEFAULT_S *pstAwbSnsDft)
{
    ISP_SNS_STATE_S *pstSnsState = GK_NULL;

    CMOS_CHECK_POINTER(pstAwbSnsDft);
    SC403J_SENSOR_GET_CTX(ViPipe, pstSnsState);
    CMOS_CHECK_POINTER(pstSnsState);

    memset(pstAwbSnsDft, 0, sizeof(AWB_SENSOR_DEFAULT_S));
    pstAwbSnsDft->u16WbRefTemp = 5000;

    pstAwbSnsDft->au16GainOffset[0] = 478;
    pstAwbSnsDft->au16GainOffset[1] = 256;
    pstAwbSnsDft->au16GainOffset[2] = 256;
    pstAwbSnsDft->au16GainOffset[3] = 497;

    pstAwbSnsDft->as32WbPara[0] = -102;
    pstAwbSnsDft->as32WbPara[1] = 358;
    pstAwbSnsDft->as32WbPara[2] = 0;
    pstAwbSnsDft->as32WbPara[3] = 183957;
    pstAwbSnsDft->as32WbPara[4] = 128;
    pstAwbSnsDft->as32WbPara[5] = -135938;
    pstAwbSnsDft->u16GoldenRgain = GOLDEN_RGAIN;
    pstAwbSnsDft->u16GoldenBgain = GOLDEN_BGAIN;

    switch (pstSnsState->enWDRMode) {
    default:
    case WDR_MODE_NONE:
        memcpy(&pstAwbSnsDft->stCcm, &g_stAwbCcm, sizeof(AWB_CCM_S));
        memcpy(&pstAwbSnsDft->stAgcTbl, &g_stAwbAgcTable, sizeof(AWB_AGC_TABLE_S));
        break;
    }

    pstAwbSnsDft->u16InitRgain = g_au16InitWBGain[ViPipe][0];
    pstAwbSnsDft->u16InitGgain = g_au16InitWBGain[ViPipe][1];
    pstAwbSnsDft->u16InitBgain = g_au16InitWBGain[ViPipe][2];
    pstAwbSnsDft->u16SampleRgain = g_au16SampleRgain[ViPipe];
    pstAwbSnsDft->u16SampleBgain = g_au16SampleBgain[ViPipe];

    return GK_SUCCESS;
}

static GK_S32 cmos_init_awb_exp_function(AWB_SENSOR_EXP_FUNC_S *pstExpFuncs)
{
    CMOS_CHECK_POINTER(pstExpFuncs);

    memset(pstExpFuncs, 0, sizeof(AWB_SENSOR_EXP_FUNC_S));
    pstExpFuncs->pfn_cmos_get_awb_default = cmos_get_awb_default;

    return GK_SUCCESS;
}

static ISP_CMOS_DNG_COLORPARAM_S g_stDngColorParam = {
    {378, 256, 430},
    {439, 256, 439}
};

static GK_S32 cmos_get_isp_default(VI_PIPE ViPipe, ISP_CMOS_DEFAULT_S *pstDef)
{
    ISP_SNS_STATE_S *pstSnsState = GK_NULL;

    CMOS_CHECK_POINTER(pstDef);
    SC403J_SENSOR_GET_CTX(ViPipe, pstSnsState);
    CMOS_CHECK_POINTER(pstSnsState);

    memset(pstDef, 0, sizeof(ISP_CMOS_DEFAULT_S));

    pstDef->unKey.bit1Ca       = 1;
    pstDef->pstCa              = &g_stIspCA;
    pstDef->unKey.bit1Dpc      = 1;
    pstDef->pstDpc             = &g_stCmosDpc;
    pstDef->unKey.bit1Wdr      = 1;
    pstDef->pstWdr             = &g_stIspWDR;
    pstDef->unKey.bit1Lsc      = 0;
    pstDef->pstLsc             = &g_stCmosLsc;
    pstDef->unKey.bit1PreGamma = 0;
    pstDef->pstPreGamma        = &g_stPreGamma;

    switch (pstSnsState->enWDRMode) {
    default:
    case WDR_MODE_NONE:
        pstDef->unKey.bit1Demosaic       = 1;
        pstDef->pstDemosaic              = &g_stIspDemosaic;
        pstDef->unKey.bit1Sharpen        = 1;
        pstDef->pstSharpen               = &g_stIspYuvSharpen;
        pstDef->unKey.bit1Drc            = 1;
        pstDef->pstDrc                   = &g_stIspDRC;
        pstDef->unKey.bit1BayerNr        = 1;
        pstDef->pstBayerNr               = &g_stIspBayerNr;
        pstDef->unKey.bit1AntiFalseColor = 1;
        pstDef->pstAntiFalseColor        = &g_stIspAntiFalseColor;
        pstDef->unKey.bit1Ldci           = 1;
        pstDef->pstLdci                  = &g_stIspLdci;
        pstDef->unKey.bit1Gamma          = 1;
        pstDef->pstGamma                 = &g_stIspGamma;
        pstDef->unKey.bit1Ge             = 1;
        pstDef->pstGe                    = &g_stIspGe;
        pstDef->unKey.bit1Dehaze         = 1;
        pstDef->pstDehaze                = &g_stIspDehaze;
        pstDef->unKey.bit1Lcac           = 0;
        pstDef->pstLcac                  = &g_stIspLCac;
        pstDef->unKey.bit1Rgbir          = 0;
        memcpy(&pstDef->stNoiseCalibration, &g_stIspNoiseCalibratio, sizeof(ISP_CMOS_NOISE_CALIBRATION_S));
        break;
    }

    pstDef->stSensorMode.u32SensorID = SC403J_ID;
    pstDef->stSensorMode.u8SensorMode = pstSnsState->u8ImgMode;

    memcpy(&pstDef->stDngColorParam, &g_stDngColorParam, sizeof(ISP_CMOS_DNG_COLORPARAM_S));

    switch (pstSnsState->u8ImgMode) {
    default:
    case SC403J_SENSOR_4M_25FPS_LINEAR_MODE:
        pstDef->stSensorMode.stDngRawFormat.u8BitsPerSample = 10;
        pstDef->stSensorMode.stDngRawFormat.u32WhiteLevel = 1023;
        break;
    }

    pstDef->stSensorMode.stDngRawFormat.stDefaultScale.stDefaultScaleH.u32Denominator = 1;
    pstDef->stSensorMode.stDngRawFormat.stDefaultScale.stDefaultScaleH.u32Numerator = 1;
    pstDef->stSensorMode.stDngRawFormat.stDefaultScale.stDefaultScaleV.u32Denominator = 1;
    pstDef->stSensorMode.stDngRawFormat.stDefaultScale.stDefaultScaleV.u32Numerator = 1;
    pstDef->stSensorMode.stDngRawFormat.stCfaRepeatPatternDim.u16RepeatPatternDimRows = 2;
    pstDef->stSensorMode.stDngRawFormat.stCfaRepeatPatternDim.u16RepeatPatternDimCols = 2;
    pstDef->stSensorMode.stDngRawFormat.stBlcRepeatDim.u16BlcRepeatRows = 2;
    pstDef->stSensorMode.stDngRawFormat.stBlcRepeatDim.u16BlcRepeatCols = 2;
    pstDef->stSensorMode.stDngRawFormat.enCfaLayout = CFALAYOUT_TYPE_RECTANGULAR;
    pstDef->stSensorMode.stDngRawFormat.au8CfaPlaneColor[0] = 0;
    pstDef->stSensorMode.stDngRawFormat.au8CfaPlaneColor[1] = 1;
    pstDef->stSensorMode.stDngRawFormat.au8CfaPlaneColor[2] = 2;
    /* BGGR: B=2, Gb=1, Gr=1, R=0 (matched against Isp_Bayer=BAYER_BGGR) */
    pstDef->stSensorMode.stDngRawFormat.au8CfaPattern[0] = 2;
    pstDef->stSensorMode.stDngRawFormat.au8CfaPattern[1] = 1;
    pstDef->stSensorMode.stDngRawFormat.au8CfaPattern[2] = 1;
    pstDef->stSensorMode.stDngRawFormat.au8CfaPattern[3] = 0;
    pstDef->stSensorMode.bValidDngRawFormat = GK_TRUE;

    return GK_SUCCESS;
}

static GK_S32 cmos_get_isp_black_level(VI_PIPE ViPipe, ISP_CMOS_BLACK_LEVEL_S *pstBlackLevel)
{
    ISP_SNS_STATE_S *pstSnsState = GK_NULL;

    CMOS_CHECK_POINTER(pstBlackLevel);
    SC403J_SENSOR_GET_CTX(ViPipe, pstSnsState);
    CMOS_CHECK_POINTER(pstSnsState);

    pstBlackLevel->bUpdate = GK_FALSE;
    pstBlackLevel->au16BlackLevel[0] = 0x100;
    pstBlackLevel->au16BlackLevel[1] = 0x100;
    pstBlackLevel->au16BlackLevel[2] = 0x100;
    pstBlackLevel->au16BlackLevel[3] = 0x100;

    return GK_SUCCESS;
}

static GK_VOID cmos_set_pixel_detect(VI_PIPE ViPipe, GK_BOOL bEnable)
{
    GK_U32 u32FullLines_5Fps;
    GK_U32 u32MaxIntTime_5Fps;
    ISP_SNS_STATE_S *pstSnsState = GK_NULL;

    SC403J_SENSOR_GET_CTX(ViPipe, pstSnsState);
    CMOS_CHECK_POINTER_VOID(pstSnsState);

    u32FullLines_5Fps = (SC403J_VMAX_4M_25FPS_LINEAR * 25U) / 5U; /* 9000 <= 0x3FFF */
    u32MaxIntTime_5Fps = u32FullLines_5Fps - EXP_OFFSET;

    if (bEnable) {
        sc403j_write_register(ViPipe, SC403J_VMAX_H_ADDR, (int)HIGH_8BITS(u32FullLines_5Fps));
        sc403j_write_register(ViPipe, SC403J_VMAX_L_ADDR, (int)LOW_8BITS(u32FullLines_5Fps));
        sc403j_write_register(ViPipe, SC403J_EXP_H_ADDR, (int)HIGHER_4BITS(u32MaxIntTime_5Fps));
        sc403j_write_register(ViPipe, SC403J_EXP_M_ADDR, (int)HIGHER_8BITS(u32MaxIntTime_5Fps));
        sc403j_write_register(ViPipe, SC403J_EXP_L_ADDR, (int)LOWER_4BITS(u32MaxIntTime_5Fps));

        sc403j_write_register(ViPipe, SC403J_DGAIN_H_ADDR, 0x00);
        sc403j_write_register(ViPipe, SC403J_DGAIN_L_ADDR, 0x80);
        sc403j_write_register(ViPipe, SC403J_AGAIN_L_ADDR, 0x00);
    } else {
        pstSnsState->u32FLStd = MIN(pstSnsState->u32FLStd, SC403J_FULL_LINES_MAX);
        pstSnsState->au32FL[0] = pstSnsState->u32FLStd;
        sc403j_write_register(ViPipe, SC403J_VMAX_H_ADDR, (int)HIGH_8BITS(pstSnsState->u32FLStd));
        sc403j_write_register(ViPipe, SC403J_VMAX_L_ADDR, (int)LOW_8BITS(pstSnsState->u32FLStd));
        pstSnsState->bSyncInit = GK_FALSE;
    }
}

static GK_S32 cmos_set_wdr_mode(VI_PIPE ViPipe, GK_U8 u8Mode)
{
    ISP_SNS_STATE_S *pstSnsState = GK_NULL;

    SC403J_SENSOR_GET_CTX(ViPipe, pstSnsState);
    CMOS_CHECK_POINTER(pstSnsState);

    pstSnsState->bSyncInit = GK_FALSE;

    switch (u8Mode) {
    case WDR_MODE_NONE:
        pstSnsState->enWDRMode = WDR_MODE_NONE;
        break;
    default:
        ISP_TRACE(MODULE_DBG_ERR, "SC403J does not support WDR mode %u!\n", u8Mode);
        return GK_FAILURE;
    }

    memset(pstSnsState->au32WDRIntTime, 0, sizeof(pstSnsState->au32WDRIntTime));
    return GK_SUCCESS;
}

static GK_S32 cmos_get_sns_regs_info(VI_PIPE ViPipe, ISP_SNS_REGS_INFO_S *pstSnsRegsInfo)
{
    GK_U32 i;
    ISP_SNS_STATE_S *pstSnsState = GK_NULL;

    CMOS_CHECK_POINTER(pstSnsRegsInfo);
    SC403J_SENSOR_GET_CTX(ViPipe, pstSnsState);
    CMOS_CHECK_POINTER(pstSnsState);

    if ((pstSnsState->bSyncInit == GK_FALSE) || (pstSnsRegsInfo->bConfig == GK_FALSE)) {
        pstSnsState->astRegsInfo[0].enSnsType = ISP_SNS_I2C_TYPE;
        pstSnsState->astRegsInfo[0].unComBus.s8I2cDev = g_aunSc403jBusInfo[ViPipe].s8I2cDev;
        pstSnsState->astRegsInfo[0].u8Cfg2ValidDelayMax = 2;
        pstSnsState->astRegsInfo[0].u32RegNum = 8;

        for (i = 0; i < pstSnsState->astRegsInfo[0].u32RegNum; i++) {
            pstSnsState->astRegsInfo[0].astI2cData[i].bUpdate = GK_TRUE;
            pstSnsState->astRegsInfo[0].astI2cData[i].u8DevAddr = smartsens_i2c_addr;
            pstSnsState->astRegsInfo[0].astI2cData[i].u32AddrByteNum = smartsens_addr_byte;
            pstSnsState->astRegsInfo[0].astI2cData[i].u32DataByteNum = smartsens_data_byte;
        }

        pstSnsState->astRegsInfo[0].astI2cData[0].u8DelayFrmNum = 0;
        pstSnsState->astRegsInfo[0].astI2cData[0].u32RegAddr    = SC403J_EXP_H_ADDR;
        pstSnsState->astRegsInfo[0].astI2cData[1].u8DelayFrmNum = 0;
        pstSnsState->astRegsInfo[0].astI2cData[1].u32RegAddr    = SC403J_EXP_M_ADDR;
        pstSnsState->astRegsInfo[0].astI2cData[2].u8DelayFrmNum = 0;
        pstSnsState->astRegsInfo[0].astI2cData[2].u32RegAddr    = SC403J_EXP_L_ADDR;
        pstSnsState->astRegsInfo[0].astI2cData[3].u8DelayFrmNum = 0;
        pstSnsState->astRegsInfo[0].astI2cData[3].u32RegAddr    = SC403J_AGAIN_L_ADDR;
        pstSnsState->astRegsInfo[0].astI2cData[4].u8DelayFrmNum = 0;
        pstSnsState->astRegsInfo[0].astI2cData[4].u32RegAddr    = SC403J_DGAIN_H_ADDR;
        pstSnsState->astRegsInfo[0].astI2cData[5].u8DelayFrmNum = 0;
        pstSnsState->astRegsInfo[0].astI2cData[5].u32RegAddr    = SC403J_DGAIN_L_ADDR;
        pstSnsState->astRegsInfo[0].astI2cData[6].u8DelayFrmNum = 0;
        pstSnsState->astRegsInfo[0].astI2cData[6].u32RegAddr    = SC403J_VMAX_H_ADDR;
        pstSnsState->astRegsInfo[0].astI2cData[7].u8DelayFrmNum = 0;
        pstSnsState->astRegsInfo[0].astI2cData[7].u32RegAddr    = SC403J_VMAX_L_ADDR;

        pstSnsState->bSyncInit = GK_TRUE;
    } else {
        for (i = 0; i < pstSnsState->astRegsInfo[0].u32RegNum; i++) {
            pstSnsState->astRegsInfo[0].astI2cData[i].bUpdate =
                (pstSnsState->astRegsInfo[0].astI2cData[i].u32Data !=
                 pstSnsState->astRegsInfo[1].astI2cData[i].u32Data)
                    ? GK_TRUE
                    : GK_FALSE;
        }
    }

    pstSnsRegsInfo->bConfig = GK_FALSE;
    memcpy(pstSnsRegsInfo, &pstSnsState->astRegsInfo[0], sizeof(ISP_SNS_REGS_INFO_S));
    memcpy(&pstSnsState->astRegsInfo[1], &pstSnsState->astRegsInfo[0], sizeof(ISP_SNS_REGS_INFO_S));

    pstSnsState->au32FL[1] = pstSnsState->au32FL[0];

    return GK_SUCCESS;
}

static GK_S32 cmos_set_image_mode(VI_PIPE ViPipe, ISP_CMOS_SENSOR_IMAGE_MODE_S *pstSensorImageMode)
{
    GK_U8 u8SensorImageMode;
    ISP_SNS_STATE_S *pstSnsState = GK_NULL;

    CMOS_CHECK_POINTER(pstSensorImageMode);
    SC403J_SENSOR_GET_CTX(ViPipe, pstSnsState);
    CMOS_CHECK_POINTER(pstSnsState);

    u8SensorImageMode = pstSnsState->u8ImgMode;
    pstSnsState->bSyncInit = GK_FALSE;

    if ((pstSensorImageMode->f32Fps <= 25.5f) &&
        (pstSnsState->enWDRMode == WDR_MODE_NONE) &&
        SC403J_RES_IS_4M(pstSensorImageMode->u16Width, pstSensorImageMode->u16Height)) {
        u8SensorImageMode = SC403J_SENSOR_4M_25FPS_LINEAR_MODE;
        pstSnsState->u32FLStd = SC403J_VMAX_4M_25FPS_LINEAR;
    } else {
        ISP_TRACE(MODULE_DBG_ERR, "Not support! Width:%u Height:%u Fps:%f WDRMode:%d\n",
                  pstSensorImageMode->u16Width,
                  pstSensorImageMode->u16Height,
                  pstSensorImageMode->f32Fps,
                  pstSnsState->enWDRMode);
        return GK_FAILURE;
    }

    if ((pstSnsState->bInit == GK_TRUE) && (u8SensorImageMode == pstSnsState->u8ImgMode)) {
        return ISP_DO_NOT_NEED_SWITCH_IMAGEMODE;
    }

    pstSnsState->u8ImgMode = u8SensorImageMode;
    pstSnsState->au32FL[0] = pstSnsState->u32FLStd;
    pstSnsState->au32FL[1] = pstSnsState->au32FL[0];

    return GK_SUCCESS;
}

static GK_VOID sensor_global_init(VI_PIPE ViPipe)
{
    ISP_SNS_STATE_S *pstSnsState = GK_NULL;

    SC403J_SENSOR_GET_CTX(ViPipe, pstSnsState);
    CMOS_CHECK_POINTER_VOID(pstSnsState);

    pstSnsState->bInit = GK_FALSE;
    pstSnsState->bSyncInit = GK_FALSE;
    pstSnsState->u8ImgMode = SC403J_SENSOR_4M_25FPS_LINEAR_MODE;
    pstSnsState->enWDRMode = WDR_MODE_NONE;
    pstSnsState->u32FLStd = SC403J_VMAX_4M_25FPS_LINEAR;
    pstSnsState->au32FL[0] = SC403J_VMAX_4M_25FPS_LINEAR;
    pstSnsState->au32FL[1] = SC403J_VMAX_4M_25FPS_LINEAR;

    memset(&pstSnsState->astRegsInfo[0], 0, sizeof(ISP_SNS_REGS_INFO_S));
    memset(&pstSnsState->astRegsInfo[1], 0, sizeof(ISP_SNS_REGS_INFO_S));

    pstSnsState->astRegsInfo[0].astI2cData[0].u32Data = 0x00;
    pstSnsState->astRegsInfo[0].astI2cData[1].u32Data = 0x5D;
    pstSnsState->astRegsInfo[0].astI2cData[2].u32Data = 0x40;
    pstSnsState->astRegsInfo[0].astI2cData[3].u32Data = 0x00;
    pstSnsState->astRegsInfo[0].astI2cData[4].u32Data = 0x00;
    pstSnsState->astRegsInfo[0].astI2cData[5].u32Data = 0x80;
    pstSnsState->astRegsInfo[0].astI2cData[6].u32Data = 0x07;
    pstSnsState->astRegsInfo[0].astI2cData[7].u32Data = 0x08;
}

static GK_S32 cmos_init_sensor_exp_function(ISP_SENSOR_EXP_FUNC_S *pstSensorExpFunc)
{
    CMOS_CHECK_POINTER(pstSensorExpFunc);

    memset(pstSensorExpFunc, 0, sizeof(ISP_SENSOR_EXP_FUNC_S));
    pstSensorExpFunc->pfn_cmos_sensor_init        = sc403j_init;
    pstSensorExpFunc->pfn_cmos_sensor_exit        = sc403j_exit;
    pstSensorExpFunc->pfn_cmos_sensor_global_init = sensor_global_init;
    pstSensorExpFunc->pfn_cmos_set_image_mode     = cmos_set_image_mode;
    pstSensorExpFunc->pfn_cmos_set_wdr_mode       = cmos_set_wdr_mode;
    pstSensorExpFunc->pfn_cmos_get_isp_default    = cmos_get_isp_default;
    pstSensorExpFunc->pfn_cmos_get_isp_black_level = cmos_get_isp_black_level;
    pstSensorExpFunc->pfn_cmos_set_pixel_detect   = cmos_set_pixel_detect;
    pstSensorExpFunc->pfn_cmos_get_sns_reg_info   = cmos_get_sns_regs_info;

    return GK_SUCCESS;
}

static GK_S32 sensor_set_bus_info(VI_PIPE ViPipe, ISP_SNS_COMMBUS_U unSNSBusInfo)
{
    g_aunSc403jBusInfo[ViPipe].s8I2cDev = unSNSBusInfo.s8I2cDev;
    return GK_SUCCESS;
}

static GK_S32 sensor_ctx_init(VI_PIPE ViPipe)
{
    ISP_SNS_STATE_S *pastSnsStateCtx = GK_NULL;

    SC403J_SENSOR_GET_CTX(ViPipe, pastSnsStateCtx);
    if (pastSnsStateCtx == GK_NULL) {
        pastSnsStateCtx = (ISP_SNS_STATE_S *)malloc(sizeof(ISP_SNS_STATE_S));
        if (pastSnsStateCtx == GK_NULL) {
            ISP_TRACE(MODULE_DBG_ERR, "Isp[%d] SnsCtx malloc memory failed!\n", ViPipe);
            return ERR_ISP_NOMEM;
        }
    }

    memset(pastSnsStateCtx, 0, sizeof(ISP_SNS_STATE_S));
    SC403J_SENSOR_SET_CTX(ViPipe, pastSnsStateCtx);
    return GK_SUCCESS;
}

static GK_VOID sensor_ctx_exit(VI_PIPE ViPipe)
{
    ISP_SNS_STATE_S *pastSnsStateCtx = GK_NULL;

    SC403J_SENSOR_GET_CTX(ViPipe, pastSnsStateCtx);
    SENSOR_FREE(pastSnsStateCtx);
    SC403J_SENSOR_RESET_CTX(ViPipe);
}

static GK_S32 sensor_register_callback(VI_PIPE ViPipe, ALG_LIB_S *pstAeLib, ALG_LIB_S *pstAwbLib)
{
    GK_S32 s32Ret;
    ISP_SENSOR_REGISTER_S stIspRegister;
    AE_SENSOR_REGISTER_S  stAeRegister;
    AWB_SENSOR_REGISTER_S stAwbRegister;
    ISP_SNS_ATTR_INFO_S   stSnsAttrInfo;

    CMOS_CHECK_POINTER(pstAeLib);
    CMOS_CHECK_POINTER(pstAwbLib);

    s32Ret = sensor_ctx_init(ViPipe);
    if (s32Ret != GK_SUCCESS) {
        return GK_FAILURE;
    }

    stSnsAttrInfo.eSensorId = SC403J_ID;

    s32Ret  = cmos_init_sensor_exp_function(&stIspRegister.stSnsExp);
    s32Ret |= GK_API_ISP_SensorRegCallBack(ViPipe, &stSnsAttrInfo, &stIspRegister);
    if (s32Ret != GK_SUCCESS) {
        ISP_TRACE(MODULE_DBG_ERR, "sensor register callback function failed!\n");
        return s32Ret;
    }

    s32Ret  = cmos_init_ae_exp_function(&stAeRegister.stSnsExp);
    s32Ret |= GK_API_AE_SensorRegCallBack(ViPipe, pstAeLib, &stSnsAttrInfo, &stAeRegister);
    if (s32Ret != GK_SUCCESS) {
        ISP_TRACE(MODULE_DBG_ERR, "sensor register callback function to ae lib failed!\n");
        return s32Ret;
    }

    s32Ret  = cmos_init_awb_exp_function(&stAwbRegister.stSnsExp);
    s32Ret |= GK_API_AWB_SensorRegCallBack(ViPipe, pstAwbLib, &stSnsAttrInfo, &stAwbRegister);
    if (s32Ret != GK_SUCCESS) {
        ISP_TRACE(MODULE_DBG_ERR, "sensor register callback function to awb lib failed!\n");
        return s32Ret;
    }

    return GK_SUCCESS;
}

static GK_S32 sensor_unregister_callback(VI_PIPE ViPipe, ALG_LIB_S *pstAeLib, ALG_LIB_S *pstAwbLib)
{
    GK_S32 s32Ret;

    CMOS_CHECK_POINTER(pstAeLib);
    CMOS_CHECK_POINTER(pstAwbLib);

    s32Ret  = GK_API_ISP_SensorUnRegCallBack(ViPipe, SC403J_ID);
    if (s32Ret != GK_SUCCESS) {
        ISP_TRACE(MODULE_DBG_ERR, "sensor unregister callback function failed!\n");
        return s32Ret;
    }

    s32Ret  = GK_API_AE_SensorUnRegCallBack(ViPipe, pstAeLib, SC403J_ID);
    if (s32Ret != GK_SUCCESS) {
        ISP_TRACE(MODULE_DBG_ERR, "sensor unregister callback function to ae lib failed!\n");
        return s32Ret;
    }

    s32Ret  = GK_API_AWB_SensorUnRegCallBack(ViPipe, pstAwbLib, SC403J_ID);
    if (s32Ret != GK_SUCCESS) {
        ISP_TRACE(MODULE_DBG_ERR, "sensor unregister callback function to awb lib failed!\n");
        return s32Ret;
    }

    sensor_ctx_exit(ViPipe);
    return GK_SUCCESS;
}

static GK_S32 sensor_set_init(VI_PIPE ViPipe, ISP_INIT_ATTR_S *pstInitAttr)
{
    CMOS_CHECK_POINTER(pstInitAttr);

    g_au32InitExposure[ViPipe]  = pstInitAttr->u32Exposure;
    g_au32LinesPer500ms[ViPipe] = pstInitAttr->u32LinesPer500ms;
    g_au16InitWBGain[ViPipe][0] = pstInitAttr->u16WBRgain;
    g_au16InitWBGain[ViPipe][1] = pstInitAttr->u16WBGgain;
    g_au16InitWBGain[ViPipe][2] = pstInitAttr->u16WBBgain;
    g_au16SampleRgain[ViPipe]   = pstInitAttr->u16SampleRgain;
    g_au16SampleBgain[ViPipe]   = pstInitAttr->u16SampleBgain;

    return GK_SUCCESS;
}

ISP_SNS_OBJ_S stSnsSc403jObj = {
    .pfnRegisterCallback   = sensor_register_callback,
    .pfnUnRegisterCallback = sensor_unregister_callback,
    .pfnStandby            = sc403j_standby,
    .pfnRestart            = sc403j_restart,
    .pfnMirrorFlip         = sc403j_mirror_flip,
    .pfnWriteReg           = sc403j_write_register,
    .pfnReadReg            = sc403j_read_register,
    .pfnSetBusInfo         = sensor_set_bus_info,
    .pfnSetInit            = sensor_set_init,
};

#ifdef __cplusplus
}
#endif

#endif /* __SC403J_CMOS_H_ */
