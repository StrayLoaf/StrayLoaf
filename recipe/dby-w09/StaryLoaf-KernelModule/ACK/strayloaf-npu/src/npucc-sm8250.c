// SPDX-License-Identifier: GPL-2.0-only

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/soc/qcom/qcom_npucc.h>

#include <dt-bindings/clock/qcom,sm8250-npucc.h>

#include "clk-alpha-pll.h"
#include "clk-branch.h"
#include "clk-rcg.h"
#include "clk-regmap.h"
#include "common.h"
#include "gdsc.h"
#include "reset.h"

#define NPU_CC_HM0_CRC_SID_FSM_CTRL	0x11a0
#define NPU_CC_HM0_CRC_MND_CFG		0x11a4
#define NPU_CC_HM1_CRC_SID_FSM_CTRL	0x11b0
#define NPU_CC_HM1_CRC_MND_CFG		0x11b4
#define NPU_CC_CRC_SID_FSM_CTRL_VAL	0x800000
#define NPU_CC_CRC_MND_CFG_VAL		0x15011

enum {
	P_BI_TCXO,
	P_GCC_NPU_GPLL0_CLK,
	P_GCC_NPU_GPLL0_DIV_CLK,
	P_NPU_CC_PLL0_OUT_EVEN,
	P_NPU_CC_PLL1_OUT_EVEN,
	P_NPU_Q6SS_PLL_OUT_MAIN,
	P_NPU_CC_CRC_DIV,
};

static const struct parent_map npu_cc_parent_map_0[] = {
	{ P_BI_TCXO, 0 },
	{ P_NPU_CC_PLL1_OUT_EVEN, 1 },
	{ P_NPU_CC_PLL0_OUT_EVEN, 2 },
	{ P_GCC_NPU_GPLL0_CLK, 4 },
	{ P_GCC_NPU_GPLL0_DIV_CLK, 5 },
};

static const struct parent_map npu_cc_parent_map_0_crc[] = {
	{ P_BI_TCXO, 0 },
	{ P_NPU_CC_PLL1_OUT_EVEN, 1 },
	{ P_NPU_CC_CRC_DIV, 2 },
	{ P_GCC_NPU_GPLL0_CLK, 4 },
	{ P_GCC_NPU_GPLL0_DIV_CLK, 5 },
};

static const struct parent_map npu_cc_parent_map_1[] = {
	{ P_BI_TCXO, 0 },
};

static const struct parent_map npu_cc_parent_map_2[] = {
	{ P_BI_TCXO, 0 },
	{ P_NPU_Q6SS_PLL_OUT_MAIN, 2 },
};

static const struct pll_vco lucid_vco[] = {
	{ 249600000, 2000000000, 0 },
};

static const struct alpha_pll_config npu_cc_pll0_config = {
	.l = 0x1f,
	.alpha = 0x4000,
	.config_ctl_val = 0x20485699,
	.config_ctl_hi_val = 0x00002261,
	.config_ctl_hi1_val = 0x329a699c,
	.user_ctl_val = 0x00000000,
	.user_ctl_hi_val = 0x00000805,
	.user_ctl_hi1_val = 0x00000000,
};

static struct clk_alpha_pll npu_cc_pll0 = {
	.offset = 0x0,
	.vco_table = lucid_vco,
	.num_vco = ARRAY_SIZE(lucid_vco),
	.regs = clk_alpha_pll_regs[CLK_ALPHA_PLL_TYPE_LUCID],
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "npu_cc_pll0",
		.parent_data = &(const struct clk_parent_data) {
			.fw_name = "bi_tcxo",
		},
		.num_parents = 1,
		.ops = &clk_alpha_pll_lucid_ops,
	},
};

static const struct clk_div_table post_div_table_npu_cc_pll0_out_even[] = {
	{ 0x0, 1 },
	{ }
};

static struct clk_alpha_pll_postdiv npu_cc_pll0_out_even = {
	.offset = 0x0,
	.post_div_shift = 8,
	.post_div_table = post_div_table_npu_cc_pll0_out_even,
	.num_post_div = ARRAY_SIZE(post_div_table_npu_cc_pll0_out_even),
	.width = 4,
	.regs = clk_alpha_pll_regs[CLK_ALPHA_PLL_TYPE_LUCID],
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "npu_cc_pll0_out_even",
		.parent_hws = (const struct clk_hw *[]) {
			&npu_cc_pll0.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_alpha_pll_postdiv_lucid_ops,
	},
};

static const struct alpha_pll_config npu_cc_pll1_config = {
	.l = 0x4e,
	.alpha = 0x2000,
	.config_ctl_val = 0x20485699,
	.config_ctl_hi_val = 0x00002261,
	.config_ctl_hi1_val = 0x329a699c,
	.user_ctl_val = 0x00000000,
	.user_ctl_hi_val = 0x00000805,
	.user_ctl_hi1_val = 0x00000000,
};

static struct clk_alpha_pll npu_cc_pll1 = {
	.offset = 0x400,
	.vco_table = lucid_vco,
	.num_vco = ARRAY_SIZE(lucid_vco),
	.regs = clk_alpha_pll_regs[CLK_ALPHA_PLL_TYPE_LUCID],
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "npu_cc_pll1",
		.parent_data = &(const struct clk_parent_data) {
			.fw_name = "bi_tcxo",
		},
		.num_parents = 1,
		.ops = &clk_alpha_pll_lucid_ops,
	},
};

static const struct clk_div_table post_div_table_npu_cc_pll1_out_even[] = {
	{ 0x0, 1 },
	{ }
};

static struct clk_alpha_pll_postdiv npu_cc_pll1_out_even = {
	.offset = 0x400,
	.post_div_shift = 8,
	.post_div_table = post_div_table_npu_cc_pll1_out_even,
	.num_post_div = ARRAY_SIZE(post_div_table_npu_cc_pll1_out_even),
	.width = 4,
	.regs = clk_alpha_pll_regs[CLK_ALPHA_PLL_TYPE_LUCID],
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "npu_cc_pll1_out_even",
		.parent_hws = (const struct clk_hw *[]) {
			&npu_cc_pll1.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_alpha_pll_postdiv_lucid_ops,
	},
};

static const struct alpha_pll_config npu_q6ss_pll_config = {
	.l = 0xf,
	.alpha = 0xa000,
	.config_ctl_val = 0x20485699,
	.config_ctl_hi_val = 0x00002261,
	.config_ctl_hi1_val = 0x329a699c,
	.user_ctl_val = 0x00000000,
	.user_ctl_hi_val = 0x00000805,
	.user_ctl_hi1_val = 0x00000000,
};

static struct clk_alpha_pll npu_q6ss_pll = {
	.offset = 0x10000,
	.vco_table = lucid_vco,
	.num_vco = ARRAY_SIZE(lucid_vco),
	.regs = clk_alpha_pll_regs[CLK_ALPHA_PLL_TYPE_LUCID],
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "npu_q6ss_pll",
		.parent_data = &(const struct clk_parent_data) {
			.fw_name = "bi_tcxo",
		},
		.num_parents = 1,
		.ops = &clk_alpha_pll_lucid_ops,
	},
};

static struct clk_fixed_factor npu_cc_crc_div = {
	.mult = 1,
	.div = 2,
	.hw.init = &(const struct clk_init_data) {
		.name = "npu_cc_crc_div",
		.parent_hws = (const struct clk_hw *[]) {
			&npu_cc_pll0_out_even.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_fixed_factor_ops,
	},
};

static const struct clk_parent_data npu_cc_parent_data_0[] = {
	{ .fw_name = "bi_tcxo" },
	{ .hw = &npu_cc_pll1_out_even.clkr.hw },
	{ .hw = &npu_cc_pll0_out_even.clkr.hw },
	{ .fw_name = "gpll0" },
	{ .fw_name = "gpll0_div" },
};

static const struct clk_parent_data npu_cc_parent_data_0_crc[] = {
	{ .fw_name = "bi_tcxo" },
	{ .hw = &npu_cc_pll1_out_even.clkr.hw },
	{ .hw = &npu_cc_crc_div.hw },
	{ .fw_name = "gpll0" },
	{ .fw_name = "gpll0_div" },
};

static const struct clk_parent_data npu_cc_parent_data_1_ao[] = {
	{ .fw_name = "bi_tcxo_ao" },
};

static const struct clk_parent_data npu_cc_parent_data_2[] = {
	{ .fw_name = "bi_tcxo" },
	{ .hw = &npu_q6ss_pll.clkr.hw },
};

static const struct freq_tbl ftbl_npu_cc_cal_hm0_clk_src[] = {
	F(300000000, P_NPU_CC_CRC_DIV, 1, 0, 0),
	F(406000000, P_NPU_CC_CRC_DIV, 1, 0, 0),
	F(533000000, P_NPU_CC_CRC_DIV, 1, 0, 0),
	F(730000000, P_NPU_CC_CRC_DIV, 1, 0, 0),
	F(920000000, P_NPU_CC_CRC_DIV, 1, 0, 0),
	F(1000000000, P_NPU_CC_CRC_DIV, 1, 0, 0),
	{ }
};

static struct clk_rcg2 npu_cc_cal_hm0_clk_src = {
	.cmd_rcgr = 0x1100,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = npu_cc_parent_map_0_crc,
	.freq_tbl = ftbl_npu_cc_cal_hm0_clk_src,
	.hw_clk_ctrl = true,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "npu_cc_cal_hm0_clk_src",
		.parent_data = npu_cc_parent_data_0_crc,
		.num_parents = ARRAY_SIZE(npu_cc_parent_data_0_crc),
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_rcg2_ops,
	},
};

static struct clk_rcg2 npu_cc_cal_hm1_clk_src = {
	.cmd_rcgr = 0x1140,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = npu_cc_parent_map_0_crc,
	.freq_tbl = ftbl_npu_cc_cal_hm0_clk_src,
	.hw_clk_ctrl = true,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "npu_cc_cal_hm1_clk_src",
		.parent_data = npu_cc_parent_data_0_crc,
		.num_parents = ARRAY_SIZE(npu_cc_parent_data_0_crc),
		.ops = &clk_rcg2_ops,
	},
};

static const struct freq_tbl ftbl_npu_cc_core_clk_src[] = {
	F(100000000, P_GCC_NPU_GPLL0_DIV_CLK, 3, 0, 0),
	F(200000000, P_GCC_NPU_GPLL0_CLK, 3, 0, 0),
	F(333333333, P_NPU_CC_PLL1_OUT_EVEN, 4.5, 0, 0),
	F(428571429, P_NPU_CC_PLL1_OUT_EVEN, 3.5, 0, 0),
	F(500000000, P_NPU_CC_PLL1_OUT_EVEN, 3, 0, 0),
	{ }
};

static struct clk_rcg2 npu_cc_core_clk_src = {
	.cmd_rcgr = 0x1010,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = npu_cc_parent_map_0,
	.freq_tbl = ftbl_npu_cc_core_clk_src,
	.hw_clk_ctrl = true,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "npu_cc_core_clk_src",
		.parent_data = npu_cc_parent_data_0,
		.num_parents = ARRAY_SIZE(npu_cc_parent_data_0),
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_rcg2_ops,
	},
};

static const struct freq_tbl ftbl_npu_cc_lmh_clk_src[] = {
	F(100000000, P_GCC_NPU_GPLL0_DIV_CLK, 3, 0, 0),
	F(200000000, P_GCC_NPU_GPLL0_CLK, 3, 0, 0),
	F(214285714, P_NPU_CC_PLL1_OUT_EVEN, 7, 0, 0),
	F(300000000, P_NPU_CC_PLL1_OUT_EVEN, 5, 0, 0),
	{ }
};

static struct clk_rcg2 npu_cc_lmh_clk_src = {
	.cmd_rcgr = 0x1060,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = npu_cc_parent_map_0,
	.freq_tbl = ftbl_npu_cc_lmh_clk_src,
	.hw_clk_ctrl = true,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "npu_cc_lmh_clk_src",
		.parent_data = npu_cc_parent_data_0,
		.num_parents = ARRAY_SIZE(npu_cc_parent_data_0),
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_rcg2_ops,
	},
};

static const struct freq_tbl ftbl_npu_cc_xo_clk_src[] = {
	F(19200000, P_BI_TCXO, 1, 0, 0),
	{ }
};

static struct clk_rcg2 npu_cc_xo_clk_src = {
	.cmd_rcgr = 0x1400,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = npu_cc_parent_map_1,
	.freq_tbl = ftbl_npu_cc_xo_clk_src,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "npu_cc_xo_clk_src",
		.parent_data = npu_cc_parent_data_1_ao,
		.num_parents = ARRAY_SIZE(npu_cc_parent_data_1_ao),
		.ops = &clk_rcg2_ops,
	},
};

static const struct freq_tbl ftbl_npu_dsp_core_clk_src[] = {
	F(300000000, P_NPU_Q6SS_PLL_OUT_MAIN, 1, 0, 0),
	F(400000000, P_NPU_Q6SS_PLL_OUT_MAIN, 1, 0, 0),
	F(500000000, P_NPU_Q6SS_PLL_OUT_MAIN, 1, 0, 0),
	F(660000000, P_NPU_Q6SS_PLL_OUT_MAIN, 1, 0, 0),
	F(800000000, P_NPU_Q6SS_PLL_OUT_MAIN, 1, 0, 0),
	{ }
};

static struct clk_rcg2 npu_dsp_core_clk_src = {
	.cmd_rcgr = 0x28,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = npu_cc_parent_map_2,
	.freq_tbl = ftbl_npu_dsp_core_clk_src,
	.hw_clk_ctrl = true,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "npu_dsp_core_clk_src",
		.parent_data = npu_cc_parent_data_2,
		.num_parents = ARRAY_SIZE(npu_cc_parent_data_2),
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_rcg2_ops,
	},
};

#define NPU_BRANCH_ROOT(_name, _reg, _halt, _flags)			\
static struct clk_branch _name = {					\
	.halt_reg = _reg,						\
	.halt_check = _halt,						\
	.clkr = {							\
		.enable_reg = _reg,					\
		.enable_mask = BIT(0),					\
		.hw.init = &(const struct clk_init_data) {		\
			.name = #_name,					\
			.flags = _flags,				\
			.ops = &clk_branch2_ops,			\
		},							\
	},								\
}

#define NPU_BRANCH(_name, _reg, _halt, _parent, _flags)			\
static struct clk_branch _name = {					\
	.halt_reg = _reg,						\
	.halt_check = _halt,						\
	.clkr = {							\
		.enable_reg = _reg,					\
		.enable_mask = BIT(0),					\
		.hw.init = &(const struct clk_init_data) {		\
			.name = #_name,					\
			.parent_hws = (const struct clk_hw *[]) {	\
				&(_parent).clkr.hw,			\
			},						\
			.num_parents = 1,				\
			.flags = _flags,				\
			.ops = &clk_branch2_ops,			\
		},							\
	},								\
}

NPU_BRANCH(npu_cc_bto_core_clk, 0x10dc, BRANCH_HALT,
	   npu_cc_xo_clk_src, CLK_SET_RATE_PARENT | CLK_DONT_HOLD_STATE);
NPU_BRANCH(npu_cc_bwmon_clk, 0x10d8, BRANCH_HALT,
	   npu_cc_xo_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_cal_hm0_cdc_clk, 0x1098, BRANCH_HALT,
	   npu_cc_cal_hm0_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_cal_hm0_clk, 0x1110, BRANCH_HALT,
	   npu_cc_cal_hm0_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_cal_hm0_dpm_ip_clk, 0x109c, BRANCH_HALT,
	   npu_cc_cal_hm0_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_cal_hm0_perf_cnt_clk, 0x10a0, BRANCH_HALT,
	   npu_cc_cal_hm0_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_cal_hm1_cdc_clk, 0x10a4, BRANCH_HALT,
	   npu_cc_cal_hm1_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_cal_hm1_clk, 0x1150, BRANCH_HALT,
	   npu_cc_cal_hm1_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_cal_hm1_dpm_ip_clk, 0x10a8, BRANCH_HALT,
	   npu_cc_cal_hm1_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_cal_hm1_perf_cnt_clk, 0x10ac, BRANCH_HALT,
	   npu_cc_cal_hm1_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_core_clk, 0x1030, BRANCH_HALT,
	   npu_cc_core_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_dl_dpm_clk, 0x1238, BRANCH_HALT,
	   npu_cc_lmh_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_dl_llm_clk, 0x1234, BRANCH_HALT,
	   npu_cc_lmh_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_dpm_clk, 0x107c, BRANCH_HALT,
	   npu_cc_lmh_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH_ROOT(npu_cc_dpm_temp_clk, 0x10c4, BRANCH_HALT_DELAY, 0);
NPU_BRANCH(npu_cc_dpm_xo_clk, 0x1094, BRANCH_HALT,
	   npu_cc_xo_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_dsp_ahbm_clk, 0x1214, BRANCH_HALT,
	   npu_cc_core_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_dsp_ahbs_clk, 0x1210, BRANCH_HALT_VOTED,
	   npu_cc_core_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH_ROOT(npu_cc_dsp_axi_clk, 0x121c, BRANCH_HALT, 0);
NPU_BRANCH(npu_cc_dsp_bwmon_ahb_clk, 0x1218, BRANCH_HALT,
	   npu_cc_core_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_dsp_bwmon_clk, 0x1224, BRANCH_HALT,
	   npu_cc_xo_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_isense_clk, 0x1078, BRANCH_HALT,
	   npu_cc_lmh_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH(npu_cc_llm_clk, 0x1074, BRANCH_HALT,
	   npu_cc_lmh_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH_ROOT(npu_cc_llm_curr_clk, 0x10d4, BRANCH_HALT_DELAY, 0);
NPU_BRANCH_ROOT(npu_cc_llm_temp_clk, 0x10c8, BRANCH_HALT_DELAY, 0);
NPU_BRANCH(npu_cc_llm_xo_clk, 0x1090, BRANCH_HALT,
	   npu_cc_xo_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH_ROOT(npu_cc_noc_ahb_clk, 0x10c0, BRANCH_HALT, 0);
NPU_BRANCH_ROOT(npu_cc_noc_axi_clk, 0x10b8, BRANCH_HALT, 0);
NPU_BRANCH_ROOT(npu_cc_noc_dma_clk, 0x10b0, BRANCH_HALT, 0);
NPU_BRANCH(npu_cc_rsc_xo_clk, 0x10e0, BRANCH_HALT,
	   npu_cc_xo_clk_src, CLK_SET_RATE_PARENT);
NPU_BRANCH_ROOT(npu_cc_s2p_clk, 0x10cc, BRANCH_HALT_DELAY, 0);
NPU_BRANCH(npu_cc_xo_clk, 0x1410, BRANCH_HALT,
	   npu_cc_xo_clk_src, CLK_IS_CRITICAL | CLK_SET_RATE_PARENT);

#undef NPU_BRANCH_ROOT
#undef NPU_BRANCH

static struct gdsc npu_core_gdsc = {
	.gdscr = 0x1004,
	.pd = {
		.name = "npu_core_gdsc",
	},
	.pwrsts = PWRSTS_OFF_ON,
	.flags = RETAIN_FF_ENABLE,
};

static struct clk_regmap *npu_cc_clocks[] = {
	[NPU_CC_BTO_CORE_CLK] = &npu_cc_bto_core_clk.clkr,
	[NPU_CC_BWMON_CLK] = &npu_cc_bwmon_clk.clkr,
	[NPU_CC_CAL_HM0_CDC_CLK] = &npu_cc_cal_hm0_cdc_clk.clkr,
	[NPU_CC_CAL_HM0_CLK] = &npu_cc_cal_hm0_clk.clkr,
	[NPU_CC_CAL_HM0_CLK_SRC] = &npu_cc_cal_hm0_clk_src.clkr,
	[NPU_CC_CAL_HM0_DPM_IP_CLK] = &npu_cc_cal_hm0_dpm_ip_clk.clkr,
	[NPU_CC_CAL_HM0_PERF_CNT_CLK] = &npu_cc_cal_hm0_perf_cnt_clk.clkr,
	[NPU_CC_CAL_HM1_CDC_CLK] = &npu_cc_cal_hm1_cdc_clk.clkr,
	[NPU_CC_CAL_HM1_CLK] = &npu_cc_cal_hm1_clk.clkr,
	[NPU_CC_CAL_HM1_CLK_SRC] = &npu_cc_cal_hm1_clk_src.clkr,
	[NPU_CC_CAL_HM1_DPM_IP_CLK] = &npu_cc_cal_hm1_dpm_ip_clk.clkr,
	[NPU_CC_CAL_HM1_PERF_CNT_CLK] = &npu_cc_cal_hm1_perf_cnt_clk.clkr,
	[NPU_CC_CORE_CLK] = &npu_cc_core_clk.clkr,
	[NPU_CC_CORE_CLK_SRC] = &npu_cc_core_clk_src.clkr,
	[NPU_CC_DL_DPM_CLK] = &npu_cc_dl_dpm_clk.clkr,
	[NPU_CC_DL_LLM_CLK] = &npu_cc_dl_llm_clk.clkr,
	[NPU_CC_DPM_CLK] = &npu_cc_dpm_clk.clkr,
	[NPU_CC_DPM_TEMP_CLK] = &npu_cc_dpm_temp_clk.clkr,
	[NPU_CC_DPM_XO_CLK] = &npu_cc_dpm_xo_clk.clkr,
	[NPU_CC_DSP_AHBM_CLK] = &npu_cc_dsp_ahbm_clk.clkr,
	[NPU_CC_DSP_AHBS_CLK] = &npu_cc_dsp_ahbs_clk.clkr,
	[NPU_CC_DSP_AXI_CLK] = &npu_cc_dsp_axi_clk.clkr,
	[NPU_CC_DSP_BWMON_AHB_CLK] = &npu_cc_dsp_bwmon_ahb_clk.clkr,
	[NPU_CC_DSP_BWMON_CLK] = &npu_cc_dsp_bwmon_clk.clkr,
	[NPU_CC_ISENSE_CLK] = &npu_cc_isense_clk.clkr,
	[NPU_CC_LLM_CLK] = &npu_cc_llm_clk.clkr,
	[NPU_CC_LLM_CURR_CLK] = &npu_cc_llm_curr_clk.clkr,
	[NPU_CC_LLM_TEMP_CLK] = &npu_cc_llm_temp_clk.clkr,
	[NPU_CC_LLM_XO_CLK] = &npu_cc_llm_xo_clk.clkr,
	[NPU_CC_LMH_CLK_SRC] = &npu_cc_lmh_clk_src.clkr,
	[NPU_CC_NOC_AHB_CLK] = &npu_cc_noc_ahb_clk.clkr,
	[NPU_CC_NOC_AXI_CLK] = &npu_cc_noc_axi_clk.clkr,
	[NPU_CC_NOC_DMA_CLK] = &npu_cc_noc_dma_clk.clkr,
	[NPU_CC_PLL0] = &npu_cc_pll0.clkr,
	[NPU_CC_PLL0_OUT_EVEN] = &npu_cc_pll0_out_even.clkr,
	[NPU_CC_PLL1] = &npu_cc_pll1.clkr,
	[NPU_CC_PLL1_OUT_EVEN] = &npu_cc_pll1_out_even.clkr,
	[NPU_CC_RSC_XO_CLK] = &npu_cc_rsc_xo_clk.clkr,
	[NPU_CC_S2P_CLK] = &npu_cc_s2p_clk.clkr,
	[NPU_CC_XO_CLK] = &npu_cc_xo_clk.clkr,
	[NPU_CC_XO_CLK_SRC] = &npu_cc_xo_clk_src.clkr,
};

static struct clk_hw *npu_cc_hws[] = {
	&npu_cc_crc_div.hw,
};

static const struct qcom_reset_map npu_cc_resets[] = {
	[NPU_CC_CAL_HM0_BCR] = { 0x10f0 },
	[NPU_CC_CAL_HM1_BCR] = { 0x1130 },
	[NPU_CC_CORE_BCR] = { 0x1000 },
	[NPU_CC_DPM_TEMP_CLK_ARES] = { 0x10c4, 2 },
	[NPU_CC_DSP_BCR] = { 0x1200 },
	[NPU_CC_LLM_CURR_CLK_ARES] = { 0x10d4, 2 },
	[NPU_CC_LLM_TEMP_CLK_ARES] = { 0x10c8, 2 },
};

static struct gdsc *npu_cc_gdscs[] = {
	[NPU_CORE_GDSC] = &npu_core_gdsc,
};

static const struct regmap_config npu_cc_regmap_config = {
	.name = "npu_cc",
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,
	.max_register = 0xa060,
	.fast_io = true,
};

static const struct qcom_cc_desc npu_cc_desc = {
	.config = &npu_cc_regmap_config,
	.clks = npu_cc_clocks,
	.num_clks = ARRAY_SIZE(npu_cc_clocks),
	.clk_hws = npu_cc_hws,
	.num_clk_hws = ARRAY_SIZE(npu_cc_hws),
	.resets = npu_cc_resets,
	.num_resets = ARRAY_SIZE(npu_cc_resets),
	.gdscs = npu_cc_gdscs,
	.num_gdscs = ARRAY_SIZE(npu_cc_gdscs),
};

static struct clk_regmap *npu_dspcc_clocks[] = {
	[NPU_DSP_CORE_CLK_SRC] = &npu_dsp_core_clk_src.clkr,
	[NPU_Q6SS_PLL] = &npu_q6ss_pll.clkr,
};

static const struct regmap_config npu_dspcc_regmap_config = {
	.name = "npu_dspcc",
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,
	.max_register = 0x10050,
	.fast_io = true,
};

static const struct qcom_cc_desc npu_dspcc_desc = {
	.config = &npu_dspcc_regmap_config,
	.clks = npu_dspcc_clocks,
	.num_clks = ARRAY_SIZE(npu_dspcc_clocks),
};

static struct regmap *npucc_regmap;
static struct regmap *npu_dspcc_regmap;

static void npucc_configure_regs(void)
{
	if (npucc_regmap) {
		clk_lucid_pll_configure(&npu_cc_pll0, npucc_regmap,
					&npu_cc_pll0_config);
		clk_lucid_pll_configure(&npu_cc_pll1, npucc_regmap,
					&npu_cc_pll1_config);
		regmap_write(npucc_regmap, NPU_CC_HM0_CRC_MND_CFG,
			     NPU_CC_CRC_MND_CFG_VAL);
		regmap_write(npucc_regmap, NPU_CC_HM0_CRC_SID_FSM_CTRL,
			     NPU_CC_CRC_SID_FSM_CTRL_VAL);
		regmap_write(npucc_regmap, NPU_CC_HM1_CRC_MND_CFG,
			     NPU_CC_CRC_MND_CFG_VAL);
		regmap_write(npucc_regmap, NPU_CC_HM1_CRC_SID_FSM_CTRL,
			     NPU_CC_CRC_SID_FSM_CTRL_VAL);
	}
	if (npu_dspcc_regmap)
		clk_lucid_pll_configure(&npu_q6ss_pll, npu_dspcc_regmap,
					&npu_q6ss_pll_config);
}

void qcom_npucc_reconfigure(void)
{
	npucc_configure_regs();
}
EXPORT_SYMBOL_GPL(qcom_npucc_reconfigure);

int qcom_npucc_sync_rcgs(void)
{
	static struct clk_rcg2 *const rcgs[] = {
		&npu_cc_cal_hm0_clk_src,
		&npu_cc_cal_hm1_clk_src,
		&npu_cc_core_clk_src,
		&npu_cc_lmh_clk_src,
		&npu_dsp_core_clk_src,
	};
	int i, ret = 0;

	if (!npucc_regmap || !npu_dspcc_regmap)
		return -ENODEV;

	for (i = 0; i < ARRAY_SIZE(rcgs); i++) {
		struct clk_rcg2 *rcg = rcgs[i];
		struct clk_hw *hw = &rcg->clkr.hw;
		struct clk_hw *parent = clk_hw_get_parent(hw);
		int err;

		err = clk_rcg2_ops.set_rate(hw, clk_hw_get_rate(hw),
					    parent ? clk_hw_get_rate(parent) : 0);
		if (err && !ret)
			ret = err;
	}

	return ret;
}
EXPORT_SYMBOL_GPL(qcom_npucc_sync_rcgs);

static int npucc_probe(struct platform_device *pdev)
{
	const struct qcom_cc_desc *desc = of_device_get_match_data(&pdev->dev);
	struct device *dev = &pdev->dev;
	struct clk *iface;
	struct regmap *regmap;
	int ret;

	iface = devm_clk_get_optional_enabled(dev, "iface");
	if (IS_ERR(iface))
		return dev_err_probe(dev, PTR_ERR(iface),
				     "无法打开 iface 时钟\n");

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		return ret;

	regmap = qcom_cc_map(pdev, desc);
	if (IS_ERR(regmap)) {
		pm_runtime_put(dev);
		return PTR_ERR(regmap);
	}

	if (desc == &npu_cc_desc)
		npucc_regmap = regmap;
	else
		npu_dspcc_regmap = regmap;
	npucc_configure_regs();

	ret = qcom_cc_really_probe(dev, desc, regmap);
	pm_runtime_put(dev);

	return ret;
}

static const struct of_device_id npucc_of_match[] = {
	{ .compatible = "qcom,sm8250-npucc", .data = &npu_cc_desc },
	{ .compatible = "qcom,sm8250-npudspcc", .data = &npu_dspcc_desc },
	{ }
};
MODULE_DEVICE_TABLE(of, npucc_of_match);

static struct platform_driver npucc_driver = {
	.probe = npucc_probe,
	.driver = {
		.name = "npucc-sm8250",
		.of_match_table = npucc_of_match,
	},
};
module_platform_driver(npucc_driver);

MODULE_DESCRIPTION("SM8250 NPU clock controller");
MODULE_LICENSE("GPL");
