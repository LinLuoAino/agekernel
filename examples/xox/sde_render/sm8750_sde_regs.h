#ifndef AGE_SM8750_SDE_REGS_H
#define AGE_SM8750_SDE_REGS_H

#include "age/types.h"

/*
 * Verified Snapdragon 8 Elite (SM8750 / Lenovo Legion Tab Y700 Gen 4 tb322fc)
 * Snapdragon Display Engine (SDE / DPU 11.x) hardware map extracted directly
 * from live /sys/firmware/fdt (/soc/qcom,mdss_mdp@ae00000) and msm_drm.ko.
 */
#define SM8750_MDSS_PHYS_BASE       0x0AE00000ULL
#define SM8750_MDSS_PHYS_SIZE       0x00093800ULL
#define SM8750_SDE_TOP_OFF          0x00001000U
#define SM8750_SDE_TOP_PHYS         (SM8750_MDSS_PHYS_BASE + SM8750_SDE_TOP_OFF)
#define SM8750_VBIF_PHYS_BASE       0x0AEB0000ULL
#define SM8750_REGDMA_PHYS_BASE     0x0AF80000ULL
#define MDP_HW_REV_OFF              0x000U /* Relative to SM8750_SDE_TOP_PHYS */

#define SM8750_PANEL_WIDTH          1904U
#define SM8750_PANEL_HEIGHT         3040U
#define SM8750_LM_SPLIT_X           952U  /* Dual-LM primary panel: LM0=[0,952), LM1=[952,1904) */
#define SM8750_LM_MAX_WIDTH         2560U
#define SM8750_LM_BLEND_STAGES      11U

/*
 * 10 SSPP hardware blocks (offsets directly relative to SM8750_MDSS_PHYS_BASE,
 * verified against sde_sspp_parse_dt / sde_hw_sspp_init / sde_reg_write in
 * tb322fc msm_drm.ko: sde_kms->mmio = mdp_phys = 0x0AE00000, blk_off = dt off).
 */
#define SM8750_SSPP_COUNT           10U
#define SM8750_SSPP_VIG0_OFF        0x00005000U
#define SM8750_SSPP_VIG1_OFF        0x00007000U
#define SM8750_SSPP_VIG2_OFF        0x00009000U
#define SM8750_SSPP_VIG3_OFF        0x0000B000U
#define SM8750_SSPP_DMA0_OFF        0x00025000U
#define SM8750_SSPP_DMA1_OFF        0x00027000U
#define SM8750_SSPP_DMA2_OFF        0x00029000U
#define SM8750_SSPP_DMA3_OFF        0x0002B000U
#define SM8750_SSPP_DMA4_OFF        0x0002D000U
#define SM8750_SSPP_DMA5_OFF        0x0002F000U

/* 8 Layer Mixers (LM0 + LM1 paired for primary 1904x3040 DSI panel) */
#define SM8750_LM_COUNT             8U
#define SM8750_LM0_OFF              0x00045000U
#define SM8750_LM1_OFF              0x00046000U
#define SM8750_LM_STRIDE            0x00001000U

/* 6 CTL control paths (CTL0 = primary) */
#define SM8750_CTL_COUNT            6U
#define SM8750_CTL0_OFF             0x00016000U
#define SM8750_CTL_STRIDE           0x00001000U

/* 4 DSPP & 4 INTF blocks */
#define SM8750_DSPP0_OFF            0x00055000U
#define SM8750_INTF0_OFF            0x00035000U /* DP */
#define SM8750_INTF1_OFF            0x00036000U /* DSI-0 */
#define SM8750_INTF2_OFF            0x00037000U /* DSI-1 */

/* INTF timing status registers (verified against sde_hw_intf_get_status in msm_drm.ko) */
#define INTF_TIMING_ENGINE_EN       0x000U
#define INTF_FRAME_COUNT            0x0ACU
#define INTF_LINE_COUNT             0x0B0U

/*
 * SSPP register offsets (verified via disassembly of sde_hw_sspp_setup_* in msm_drm.ko)
 * Relative to SSPP block base (SSPP_SRC_BLK).
 */
#define SSPP_SRC_SIZE               0x000U /* (height << 16) | width */
#define SSPP_SRC_XY                 0x008U /* (y << 16) | x */
#define SSPP_OUT_SIZE               0x00CU /* (height << 16) | width */
#define SSPP_OUT_XY                 0x010U /* (y << 16) | x */
#define SSPP_SRC0_ADDR              0x014U /* Plane 0 IOVA (via SDE SMMU) */
#define SSPP_SRC1_ADDR              0x018U
#define SSPP_SRC2_ADDR              0x01CU
#define SSPP_SRC3_ADDR              0x020U
#define SSPP_SRC_YSTRIDE0           0x024U
#define SSPP_SRC_YSTRIDE1           0x028U
#define SSPP_SRC_FORMAT             0x030U
#define SSPP_SRC_UNPACK_PATTERN     0x034U
#define SSPP_SRC_OP_MODE            0x038U /* bit 31 = default op mode */
#define SSPP_SRC_CONSTANT_COLOR     0x03CU /* ARGB8888 solid-fill color */
#define SSPP_CLK_CTRL               0x330U /* sde_hw_sspp_setup_clk_force_ctrl: bit 0 = force on */
#define SSPP_CLK_STATUS             0x334U
#define SSPP_CLK_CTRL_FORCE_ON      (1U << 0)

/* MultiRect (rect1) offsets */
#define SSPP_OUT_SIZE_REC1          0x160U
#define SSPP_OUT_XY_REC1            0x164U
#define SSPP_SRC_XY_REC1            0x168U
#define SSPP_SRC_SIZE_REC1          0x16CU
#define SSPP_SRC_FORMAT_REC1        0x174U
#define SSPP_SRC_UNPACK_REC1        0x178U
#define SSPP_SRC_OP_MODE_REC1       0x17CU
#define SSPP_SRC_CONST_COLOR_REC1   0x180U

/*
 * SSPP_SRC_FORMAT bits verified against tb322fc msm_drm.ko (sde_hw_sspp_setup_format):
 *   - Linear 32-bit RGB+Alpha (8-8-8-8, bpp=4, alpha_en, tight unpack): 0x000237FF
 *   - SOLID_FILL flag is bit 22 (0x00400000) inside SSPP_SRC_FORMAT (+0x30), NOT OP_MODE.
 *   - SSPP_SRC_OP_MODE (+0x38) sets bit 31 (0x80000000) in sde_hw_sspp_setup_format.
 */
#define SSPP_FMT_ARGB8888           0x000237FFU
#define SSPP_FMT_SOLID_FILL         (1U << 22)
#define SSPP_UNPACK_ARGB8888        0x03020001U /* A, R, G, B tight packed */
#define SSPP_OP_MODE_DEFAULT        0x80000000U
#define SSPP_OP_MODE_SOLID_FILL     SSPP_FMT_SOLID_FILL

/*
 * Layer Mixer register offsets verified against tb322fc msm_drm.ko
 * (DPU 11.x LM_PIPE_ORDER + sde_hw_lm_setup_blend_config_combined_alpha_v1):
 *   stage i (0..10) base = 0x40 + i * 0x30:
 *     +0x00: LM_BLENDn_OP
 *     +0x04: LM_BLENDn_FG_SRC_SEL_V1 (0x0000c0c0 = empty, 0x0000c000 | pipe_code = staged)
 *     +0x08: LM_BLENDn_CONST_ALPHA_V1 ((fg_alpha8 << 16) | bg_alpha8)
 */
#define LM_OP_MODE                  0x000U
#define LM_OP_MODE_SPLIT_LEFT_RIGHT (1U << 31)
#define LM_OUT_SIZE                 0x004U
#define LM_BORDER_COLOR_0           0x008U
#define LM_BG_SRC_SEL_V1            0x014U
#define LM_BLEND0_OP                0x040U /* stage i (0..10) at 0x40 + i*0x30 */
#define LM_BLEND_STRIDE             0x030U
#define LM_BLEND_OP_OFF             0x000U
#define LM_BLEND_FG_SRC_SEL_OFF     0x004U
#define LM_BLEND_CONST_ALPHA_OFF    0x008U
#define LM_BLEND_FG_SRC_SEL_NONE    0x0000C0C0U

/*
 * Verified against live tb322fc DPU 12.0 (mdss_rev 0xC0000000) registers &
 * sde_hw_lm_setup_color3_v1 / sde_hw_lm_setup_blend_config_combined_alpha_10_bits:
 *   bit 30 (0x40000000): Color3 stage enable (required for stage output)
 *   0x40000100: COLOR3_EN | FG_CONST + BG_CONST (solid fill / const-alpha overlay)
 *   0x40000602: COLOR3_EN | FG_PIXEL_ALPHA + BG_INV_FG_PIXEL_ALPHA (SRC_OVER)
 */
#define LM_BLEND_OP_COLOR3_EN       (1U << 30)
#define LM_BLEND_OP_CONST_ALPHA     (LM_BLEND_OP_COLOR3_EN | 0x00000100U)
#define LM_BLEND_OP_OPAQUE          LM_BLEND_OP_CONST_ALPHA
#define LM_BLEND_OP_SRC_OVER        (LM_BLEND_OP_COLOR3_EN | 0x00000602U)

/* CTL register offsets verified against sde_hw_ctl_* in tb322fc msm_drm.ko */
#define CTL_LAYER_0                 0x000U
#define CTL_FLUSH                   0x018U
#define CTL_START                   0x01CU
#define CTL_FETCH_PIPE_ACTIVE       0x0FCU
#define CTL_PIPE_ACTIVE             0x12CU
#define CTL_LM_ACTIVE               0x130U
#define CTL_FLUSH_EXT0              0x13CU
#define CTL_FLUSH_EXT1              0x140U
#define CTL_FLUSH_EXT2              0x144U
#define CTL_FLUSH_EXT3              0x148U
#define CTL_FLUSH_CTL_BIT           17U

/*
 * Verified msm_drm.ko (SM8750 / Android 15 6.6.118) kernel struct offsets:
 *   msm_drm_private->kms      : +0x008
 *   sde_kms->dev              : +0x088
 *   sde_kms->catalog          : +0x098
 *   sde_kms->mmio             : +0x6f0
 *   sde_kms->rm               : +0x878 (sizeof(struct sde_rm) == 0x178)
 *   sde_kms->rm_init          : +0x9f0
 *
 *   struct sde_rm:
 *     +0x000: struct drm_device *dev
 *     +0x008: struct list_head rsvps
 *     +0x018: struct list_head hw_blks[15]  (each 16 bytes)
 *     +0x108: struct sde_hw_mdp *hw_mdp
 *
 *   struct sde_rm_hw_blk:
 *     +0x00: struct list_head list
 *     +0x10: struct sde_rm_rsvp *rsvp
 *     +0x18: struct sde_rm_rsvp *rsvp_nxt
 *     +0x20: uint32_t type
 *     +0x24: uint32_t id
 *     +0x28: struct sde_hw_blk *hw
 *
 *   struct sde_rm_rsvp:
 *     +0x00: struct list_head list
 *     +0x10: uint32_t enc_id
 *     +0x14: uint32_t seq
 */
#define SDE_KMS_OFF_DEV             0x088U
#define SDE_KMS_OFF_CATALOG         0x098U
#define SDE_KMS_OFF_MMIO            0x6f0U
#define SDE_KMS_OFF_RM              0x878U
#define SDE_KMS_OFF_RM_INIT         0x9f0U

#define SDE_RM_OFF_DEV              0x000U
#define SDE_RM_OFF_RSVPS            0x008U
#define SDE_RM_OFF_HW_BLKS          0x018U
#define SDE_RM_OFF_HW_MDP           0x108U
#define SDE_RM_HW_BLK_TYPE_MAX      15U

#define SDE_RM_BLK_OFF_LIST         0x00U
#define SDE_RM_BLK_OFF_RSVP         0x10U
#define SDE_RM_BLK_OFF_RSVP_NXT     0x18U
#define SDE_RM_BLK_OFF_TYPE         0x20U
#define SDE_RM_BLK_OFF_ID           0x24U
#define SDE_RM_BLK_OFF_HW           0x28U

#define SDE_RM_RSVP_OFF_ENC_ID      0x10U
#define SDE_RM_RSVP_OFF_SEQ         0x14U

/* Verified live against SM8750 msm_drm.ko struct sde_rm->hw_blks[15] (54 blocks) */
enum sde_hw_blk_type_id {
    SDE_BLK_TOP      = 0,
    SDE_BLK_SSPP     = 1,  /* Managed per drm_plane (sde_plane->pipe_hw) on SM8750 */
    SDE_BLK_LM       = 2,  /* 12 blocks (id 1..12; LM1+LM2 active on primary DSI) */
    SDE_BLK_DSPP     = 3,  /* 4 blocks (id 1..4; DSPP1+DSPP2 active) */
    SDE_BLK_DS       = 4,  /* 4 Dest Scaler blocks (id 1..4) */
    SDE_BLK_CTL      = 5,  /* 6 CTL paths (id 1..6; CTL1 active on primary) */
    SDE_BLK_CDM      = 6,  /* 1 CDM block */
    SDE_BLK_PINGPONG = 7,  /* 12 PingPong blocks (PP1+PP2 active) */
    SDE_BLK_INTF     = 8,  /* 4 INTF blocks (INTF2+INTF3 dual-DSI active) */
    SDE_BLK_WB       = 9,  /* 2 Writeback blocks */
    SDE_BLK_DSC      = 10, /* 8 DSC blocks (DSC1+DSC2 active) */
    SDE_BLK_MERGE_3D = 11, /* Merge3D blocks */
};

#endif
