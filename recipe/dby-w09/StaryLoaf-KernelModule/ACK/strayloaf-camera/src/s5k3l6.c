// SPDX-License-Identifier: GPL-2.0

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/units.h>
#include <media/media-entity.h>
#include <media/v4l2-async.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-common.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#define S5K3L6_MCLK_24MHZ	(24 * HZ_PER_MHZ)
#define S5K3L6_MCLK_25MHZ	(25 * HZ_PER_MHZ)
#define S5K3L6_DATA_LANES	4

#define S5K3L6_LINK_FREQ_537P5MHZ	(537500ULL * HZ_PER_KHZ)
#define S5K3L6_LINK_FREQ_600MHZ	(600ULL * HZ_PER_MHZ)
#define S5K3L6_LINK_FREQ_625MHZ	(625ULL * HZ_PER_MHZ)

#define S5K3L6_PIXEL_RATE	(480ULL * HZ_PER_MHZ)

#define S5K3L6_PIXEL_ARRAY_WIDTH	4224
#define S5K3L6_PIXEL_ARRAY_HEIGHT	3136
#define S5K3L6_ACTIVE_LEFT	8
#define S5K3L6_ACTIVE_TOP	8
#define S5K3L6_ACTIVE_WIDTH	4208
#define S5K3L6_ACTIVE_HEIGHT	3120

#define S5K3L6_CHIP_ID		0x30c6

#define S5K3L6_REG_CHIP_ID	CCI_REG16(0x0000)
#define S5K3L6_REG_MODE_SELECT	CCI_REG8(0x0100)
#define S5K3L6_MODE_STANDBY	0x00
#define S5K3L6_MODE_STREAMING	0x01

#define S5K3L6_REG_LANE_MODE	CCI_REG8(0x0114)
#define S5K3L6_REG_DATA_FORMAT	CCI_REG16(0x0112)
#define S5K3L6_DATA_FORMAT_RAW8		0x0808
#define S5K3L6_DATA_FORMAT_RAW10	0x0a0a

#define S5K3L6_REG_OP_PLL_MULTIPLIER	CCI_REG16(0x030e)
#define S5K3L6_REG_REQUESTED_LINK_RATE	CCI_REG16(0x0820)
#define S5K3L6_REG_FRAME_LENGTH	CCI_REG16(0x0340)
#define S5K3L6_REG_LINE_LENGTH		CCI_REG16(0x0342)
#define S5K3L6_REG_X_ADDR_START	CCI_REG16(0x0344)
#define S5K3L6_REG_Y_ADDR_START	CCI_REG16(0x0346)
#define S5K3L6_REG_X_ADDR_END		CCI_REG16(0x0348)
#define S5K3L6_REG_Y_ADDR_END		CCI_REG16(0x034a)
#define S5K3L6_REG_X_OUTPUT_SIZE	CCI_REG16(0x034c)
#define S5K3L6_REG_Y_OUTPUT_SIZE	CCI_REG16(0x034e)

#define S5K3L6_REG_EXPOSURE	CCI_REG16(0x0202)
#define S5K3L6_EXPOSURE_MIN	2
#define S5K3L6_EXPOSURE_MARGIN	2

#define S5K3L6_REG_ANALOG_GAIN		CCI_REG16(0x0204)
#define S5K3L6_ANALOG_GAIN_MIN		0x20
#define S5K3L6_ANALOG_GAIN_MAX		0x200
#define S5K3L6_ANALOG_GAIN_DEFAULT	0x20

#define S5K3L6_REG_DIGITAL_GAIN		CCI_REG16(0x020e)
#define S5K3L6_DIGITAL_GAIN_MIN		0x100
#define S5K3L6_DIGITAL_GAIN_MAX		0x300
#define S5K3L6_DIGITAL_GAIN_DEFAULT	0x100

#define S5K3L6_REG_TEST_PATTERN	CCI_REG8(0x0601)

#define S5K3L6_REG_BPC		CCI_REG8(0x3403)
#define S5K3L6_BPC_FILTER	BIT(0)
#define S5K3L6_BPC_AF_FILTER	BIT(2)

#define S5K3L6_REG_PLL_PD		CCI_REG8(0x3c1e)
#define S5K3L6_REG_MIPI_CONTINUOUS	CCI_REG8(0x38a1)

static const s64 s5k3l6_link_freq_menu[] = {
	S5K3L6_LINK_FREQ_537P5MHZ,
	S5K3L6_LINK_FREQ_600MHZ,
	S5K3L6_LINK_FREQ_625MHZ,
};

static const char * const s5k3l6_supply_names[] = {
	"vddio",
	"vdda",
	"vddd",
};

#define S5K3L6_NUM_SUPPLIES	ARRAY_SIZE(s5k3l6_supply_names)

struct s5k3l6_mode {
	u32 width;
	u32 height;
	u32 code;
	u32 hts;
	u32 vts;
	u32 data_format;
	u16 op_pll_multiplier;
	u8 binning;
	u8 link_freq_index;

	const struct cci_reg_sequence *regs;
	unsigned int num_regs;
};

struct s5k3l6 {
	struct device *dev;
	struct regmap *regmap;
	struct clk *mclk;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data supplies[S5K3L6_NUM_SUPPLIES];

	struct v4l2_subdev sd;
	struct media_pad pad;

	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *exposure;

	const struct s5k3l6_mode *mode;
};

static inline struct s5k3l6 *to_s5k3l6(struct v4l2_subdev *sd)
{
	return container_of(sd, struct s5k3l6, sd);
}

static const struct cci_reg_sequence s5k3l6_binning_4x4[] = {
	{ CCI_REG8(0x0900), 0x01 },
	{ CCI_REG8(0x0901), 0x44 },
	{ CCI_REG8(0x0387), 0x07 },
	{ CCI_REG16(0x3090), 0x8000 },
	{ CCI_REG16(0x314a), 0x5f02 },
	{ CCI_REG16(0x32b2), 0x0006 },
	{ CCI_REG16(0x32b4), 0x0006 },
	{ CCI_REG16(0x32b6), 0x0006 },
	{ CCI_REG16(0x32b8), 0x0006 },
	{ CCI_REG16(0x3238), 0x000a },
	{ CCI_REG16(0x380c), 0x003b },
};

static const struct cci_reg_sequence s5k3l6_binning_2x2[] = {
	{ CCI_REG8(0x0900), 0x01 },
	{ CCI_REG8(0x0901), 0x22 },
	{ CCI_REG8(0x0387), 0x03 },
	{ CCI_REG16(0x3090), 0x8000 },
	{ CCI_REG16(0x314a), 0x5f02 },
	{ CCI_REG16(0x32b2), 0x0003 },
	{ CCI_REG16(0x32b4), 0x0003 },
	{ CCI_REG16(0x32b6), 0x0003 },
	{ CCI_REG16(0x32b8), 0x0003 },
	{ CCI_REG16(0x3238), 0x000b },
	{ CCI_REG16(0x380c), 0x0049 },
};

static const struct cci_reg_sequence s5k3l6_no_binning[] = {
	{ CCI_REG8(0x0900), 0x00 },
	{ CCI_REG8(0x0387), 0x01 },
	{ CCI_REG16(0x3090), 0x8800 },
	{ CCI_REG16(0x314a), 0x5f00 },
	{ CCI_REG16(0x32b2), 0x0000 },
	{ CCI_REG16(0x32b4), 0x0000 },
	{ CCI_REG16(0x32b6), 0x0000 },
	{ CCI_REG16(0x32b8), 0x0000 },
	{ CCI_REG16(0x3238), 0x000c },
	{ CCI_REG16(0x380c), 0x0090 },
};

static const struct cci_reg_sequence s5k3l6_common_regs[] = {
	{ CCI_REG16(0x0136), 0x1900 },
	{ CCI_REG16(0x0300), 0x0005 },
	{ CCI_REG16(0x0304), 0x0004 },
	{ CCI_REG16(0x0306), 0x0060 },
	{ CCI_REG16(0x030c), 0x0004 },
	{ CCI_REG16(0x3002), 0x0e00 },
	{ CCI_REG16(0x3006), 0x1000 },
	{ CCI_REG16(0x300a), 0x0c00 },
	{ CCI_REG16(0x3018), 0xc500 },
	{ CCI_REG16(0x3024), 0x0016 },
	{ CCI_REG16(0x306a), 0x2f4c },
	{ CCI_REG16(0x3070), 0x3d00 },
	{ CCI_REG16(0x3072), 0x0013 },
	{ CCI_REG16(0x3074), 0x0977 },
	{ CCI_REG16(0x3076), 0x9411 },
	{ CCI_REG16(0x307a), 0x0d20 },
	{ CCI_REG16(0x3084), 0x1314 },
	{ CCI_REG16(0x309c), 0x0640 },
	{ CCI_REG16(0x309e), 0x002d },
	{ CCI_REG16(0x3266), 0x0001 },
	{ CCI_REG16(0x3452), 0x0000 },
	{ CCI_REG16(0x345a), 0x0000 },
	{ CCI_REG16(0x345c), 0x0000 },
	{ CCI_REG16(0x345e), 0x0000 },
	{ CCI_REG16(0x3460), 0x0000 },
	{ CCI_REG16(0x38da), 0x000a },
	{ CCI_REG16(0x38dc), 0x000b },
	{ CCI_REG16(0x38d6), 0x000a },
	{ CCI_REG16(0x3932), 0x1000 },
	{ CCI_REG16(0x393e), 0x4000 },
	{ CCI_REG16(0x3c36), 0x2800 },
	{ CCI_REG16(0x3c38), 0x0028 },
	{ S5K3L6_REG_MIPI_CONTINUOUS, 0x7e },
	{ S5K3L6_REG_BPC,
	  0x42 | S5K3L6_BPC_FILTER | S5K3L6_BPC_AF_FILTER },
};

static const struct s5k3l6_mode s5k3l6_supported_modes[] = {
	{
		.width = 1052,
		.height = 780,
		.code = MEDIA_BUS_FMT_SGRBG8_1X8,
		.hts = 0x1320,
		.vts = 0x0331,
		.data_format = S5K3L6_DATA_FORMAT_RAW8,
		.op_pll_multiplier = 0x56,
		.binning = 4,
		.link_freq_index = 0,
		.regs = s5k3l6_binning_4x4,
		.num_regs = ARRAY_SIZE(s5k3l6_binning_4x4),
	}, {
		.width = 2104,
		.height = 1560,
		.code = MEDIA_BUS_FMT_SGRBG8_1X8,
		.hts = 0x1320,
		.vts = 0x0662,
		.data_format = S5K3L6_DATA_FORMAT_RAW8,
		.op_pll_multiplier = 0x56,
		.binning = 2,
		.link_freq_index = 0,
		.regs = s5k3l6_binning_2x2,
		.num_regs = ARRAY_SIZE(s5k3l6_binning_2x2),
	}, {
		.width = 4208,
		.height = 3120,
		.code = MEDIA_BUS_FMT_SGRBG8_1X8,
		.hts = 0x1320,
		.vts = 0x0cbc,
		.data_format = S5K3L6_DATA_FORMAT_RAW8,
		.op_pll_multiplier = 0x64,
		.binning = 1,
		.link_freq_index = 2,
		.regs = s5k3l6_no_binning,
		.num_regs = ARRAY_SIZE(s5k3l6_no_binning),
	}, {
		.width = 1052,
		.height = 780,
		.code = MEDIA_BUS_FMT_SGRBG10_1X10,
		.hts = 0x1320,
		.vts = 0x0331,
		.data_format = S5K3L6_DATA_FORMAT_RAW10,
		.op_pll_multiplier = 0x56,
		.binning = 4,
		.link_freq_index = 0,
		.regs = s5k3l6_binning_4x4,
		.num_regs = ARRAY_SIZE(s5k3l6_binning_4x4),
	}, {
		.width = 2104,
		.height = 1560,
		.code = MEDIA_BUS_FMT_SGRBG10_1X10,
		.hts = 0x1320,
		.vts = 0x0662,
		.data_format = S5K3L6_DATA_FORMAT_RAW10,
		.op_pll_multiplier = 0x60,
		.binning = 2,
		.link_freq_index = 1,
		.regs = s5k3l6_binning_2x2,
		.num_regs = ARRAY_SIZE(s5k3l6_binning_2x2),
	}, {
		.width = 4208,
		.height = 3120,
		.code = MEDIA_BUS_FMT_SGRBG10_1X10,
		.hts = 0x1320,
		.vts = 0x0cbc,
		.data_format = S5K3L6_DATA_FORMAT_RAW10,
		.op_pll_multiplier = 0x64,
		.binning = 1,
		.link_freq_index = 2,
		.regs = s5k3l6_no_binning,
		.num_regs = ARRAY_SIZE(s5k3l6_no_binning),
	},
};

static const char * const s5k3l6_test_pattern_menu[] = {
	"关闭",
	"纯色",
	"彩条",
};

static bool s5k3l6_code_supported(u32 code)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(s5k3l6_supported_modes); i++)
		if (s5k3l6_supported_modes[i].code == code)
			return true;

	return false;
}

static const struct s5k3l6_mode *s5k3l6_find_mode(u32 code, u32 width,
						  u32 height)
{
	const struct s5k3l6_mode *best = NULL;
	u32 best_delta = U32_MAX;
	unsigned int i;

	if (!s5k3l6_code_supported(code))
		code = s5k3l6_supported_modes[0].code;

	for (i = 0; i < ARRAY_SIZE(s5k3l6_supported_modes); i++) {
		const struct s5k3l6_mode *mode = &s5k3l6_supported_modes[i];
		u32 delta;

		if (mode->code != code)
			continue;

		delta = abs((int)mode->width - (int)width) +
			abs((int)mode->height - (int)height);
		if (!best || delta < best_delta) {
			best = mode;
			best_delta = delta;
		}
	}

	return best;
}

static void s5k3l6_fill_format(const struct s5k3l6_mode *mode,
			       struct v4l2_mbus_framefmt *fmt)
{
	fmt->code = mode->code;
	fmt->width = mode->width;
	fmt->height = mode->height;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static void s5k3l6_update_controls(struct s5k3l6 *sensor,
				   const struct s5k3l6_mode *mode)
{
	u32 hblank = mode->hts - mode->width;
	u32 vblank = mode->vts - mode->height;
	u32 exposure_max = mode->vts - S5K3L6_EXPOSURE_MARGIN;
	u32 exposure_default = min_t(u32, 0x03de, exposure_max);

	__v4l2_ctrl_s_ctrl(sensor->link_freq, mode->link_freq_index);
	__v4l2_ctrl_modify_range(sensor->hblank, hblank, hblank, 1, hblank);
	__v4l2_ctrl_modify_range(sensor->vblank, vblank,
				 0xffff - mode->height, 1, vblank);
	__v4l2_ctrl_s_ctrl(sensor->vblank, vblank);
	__v4l2_ctrl_modify_range(sensor->exposure, S5K3L6_EXPOSURE_MIN,
				 exposure_max, 1, exposure_default);
	__v4l2_ctrl_s_ctrl(sensor->exposure, exposure_default);
}

static int s5k3l6_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct s5k3l6 *sensor =
		container_of(ctrl->handler, struct s5k3l6, ctrl_handler);
	const struct s5k3l6_mode *mode = sensor->mode;
	u32 frame_length;
	u32 exposure_max;
	int active;
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		exposure_max = mode->height + ctrl->val - S5K3L6_EXPOSURE_MARGIN;
		__v4l2_ctrl_modify_range(sensor->exposure,
					 S5K3L6_EXPOSURE_MIN, exposure_max, 1,
					 sensor->exposure->default_value);
	}

	active = pm_runtime_get_if_active(sensor->dev);
	if (active <= 0)
		return active ? active : 0;

	switch (ctrl->id) {
	case V4L2_CID_ANALOGUE_GAIN:
		ret = cci_write(sensor->regmap, S5K3L6_REG_ANALOG_GAIN,
				ctrl->val, NULL);
		break;
	case V4L2_CID_DIGITAL_GAIN:
		ret = cci_write(sensor->regmap, S5K3L6_REG_DIGITAL_GAIN,
				ctrl->val, NULL);
		break;
	case V4L2_CID_EXPOSURE:
		ret = cci_write(sensor->regmap, S5K3L6_REG_EXPOSURE,
				ctrl->val, NULL);
		break;
	case V4L2_CID_VBLANK:
		frame_length = mode->height + ctrl->val;
		ret = cci_write(sensor->regmap, S5K3L6_REG_FRAME_LENGTH,
				frame_length, NULL);
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = cci_write(sensor->regmap, S5K3L6_REG_TEST_PATTERN,
				ctrl->val, NULL);
		break;
	default:
		break;
	}

	pm_runtime_put(sensor->dev);

	return ret;
}

static const struct v4l2_ctrl_ops s5k3l6_ctrl_ops = {
	.s_ctrl = s5k3l6_set_ctrl,
};

static int s5k3l6_init_controls(struct s5k3l6 *sensor)
{
	struct v4l2_ctrl_handler *handler = &sensor->ctrl_handler;
	const struct s5k3l6_mode *mode = sensor->mode;
	struct v4l2_fwnode_device_properties props;
	u32 hblank = mode->hts - mode->width;
	u32 vblank = mode->vts - mode->height;
	u32 exposure_max = mode->vts - S5K3L6_EXPOSURE_MARGIN;
	u32 exposure_default = min_t(u32, 0x03de, exposure_max);
	int ret;

	v4l2_ctrl_handler_init(handler, 10);

	sensor->link_freq =
		v4l2_ctrl_new_int_menu(handler, &s5k3l6_ctrl_ops,
				       V4L2_CID_LINK_FREQ,
				       ARRAY_SIZE(s5k3l6_link_freq_menu) - 1,
				       mode->link_freq_index,
				       s5k3l6_link_freq_menu);
	if (sensor->link_freq)
		sensor->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	sensor->pixel_rate =
		v4l2_ctrl_new_std(handler, &s5k3l6_ctrl_ops,
				  V4L2_CID_PIXEL_RATE, S5K3L6_PIXEL_RATE,
				  S5K3L6_PIXEL_RATE, 1, S5K3L6_PIXEL_RATE);
	if (sensor->pixel_rate)
		sensor->pixel_rate->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	sensor->hblank = v4l2_ctrl_new_std(handler, &s5k3l6_ctrl_ops,
					   V4L2_CID_HBLANK, hblank, hblank, 1,
					   hblank);
	if (sensor->hblank)
		sensor->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	sensor->vblank = v4l2_ctrl_new_std(handler, &s5k3l6_ctrl_ops,
					   V4L2_CID_VBLANK, vblank,
					   0xffff - mode->height, 1, vblank);

	v4l2_ctrl_new_std(handler, &s5k3l6_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  S5K3L6_ANALOG_GAIN_MIN, S5K3L6_ANALOG_GAIN_MAX, 1,
			  S5K3L6_ANALOG_GAIN_DEFAULT);

	v4l2_ctrl_new_std(handler, &s5k3l6_ctrl_ops, V4L2_CID_DIGITAL_GAIN,
			  S5K3L6_DIGITAL_GAIN_MIN, S5K3L6_DIGITAL_GAIN_MAX,
			  1, S5K3L6_DIGITAL_GAIN_DEFAULT);

	sensor->exposure =
		v4l2_ctrl_new_std(handler, &s5k3l6_ctrl_ops, V4L2_CID_EXPOSURE,
				  S5K3L6_EXPOSURE_MIN, exposure_max, 1,
				  exposure_default);

	v4l2_ctrl_new_std_menu_items(handler, &s5k3l6_ctrl_ops,
				     V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(s5k3l6_test_pattern_menu) - 1,
				     0, 0, s5k3l6_test_pattern_menu);

	if (handler->error) {
		ret = handler->error;
		goto err_free;
	}

	ret = v4l2_fwnode_device_parse(sensor->dev, &props);
	if (ret)
		goto err_free;

	ret = v4l2_ctrl_new_fwnode_properties(handler, &s5k3l6_ctrl_ops,
					      &props);
	if (ret)
		goto err_free;

	sensor->sd.ctrl_handler = handler;

	return 0;

err_free:
	v4l2_ctrl_handler_free(handler);

	return ret;
}

static int s5k3l6_write_mode(struct s5k3l6 *sensor)
{
	const struct s5k3l6_mode *mode = sensor->mode;
	u64 link_freq = s5k3l6_link_freq_menu[mode->link_freq_index];
	u16 link_rate = div_u64(link_freq, HZ_PER_MHZ) * 2;
	u32 crop_width = mode->width * mode->binning;
	u32 crop_height = mode->height * mode->binning;
	u32 x_start = S5K3L6_ACTIVE_LEFT;
	u32 y_start = S5K3L6_ACTIVE_TOP;
	u32 x_end = x_start + crop_width - 1;
	u32 y_end = y_start + crop_height - 1;
	struct cci_reg_sequence crop_regs[] = {
		{ S5K3L6_REG_X_OUTPUT_SIZE, mode->width },
		{ S5K3L6_REG_Y_OUTPUT_SIZE, mode->height },
		{ S5K3L6_REG_Y_ADDR_START, y_start },
		{ S5K3L6_REG_Y_ADDR_END, y_end },
		{ S5K3L6_REG_X_ADDR_START, x_start },
		{ S5K3L6_REG_X_ADDR_END, x_end },
	};
	struct cci_reg_sequence format_regs[] = {
		{ S5K3L6_REG_DATA_FORMAT, mode->data_format },
		{ S5K3L6_REG_LANE_MODE, S5K3L6_DATA_LANES - 1 },
		{ S5K3L6_REG_OP_PLL_MULTIPLIER, mode->op_pll_multiplier },
		{ S5K3L6_REG_REQUESTED_LINK_RATE, link_rate },
		{ S5K3L6_REG_LINE_LENGTH, mode->hts },
	};
	int ret = 0;

	cci_multi_reg_write(sensor->regmap, crop_regs,
			    ARRAY_SIZE(crop_regs), &ret);
	cci_multi_reg_write(sensor->regmap, mode->regs, mode->num_regs, &ret);
	cci_multi_reg_write(sensor->regmap, s5k3l6_common_regs,
			    ARRAY_SIZE(s5k3l6_common_regs), &ret);
	cci_multi_reg_write(sensor->regmap, format_regs,
			    ARRAY_SIZE(format_regs), &ret);

	return ret;
}

static int s5k3l6_enable_streams(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state, u32 pad,
				 u64 streams_mask)
{
	struct s5k3l6 *sensor = to_s5k3l6(sd);
	int ret;

	ret = pm_runtime_resume_and_get(sensor->dev);
	if (ret)
		return ret;

	cci_write(sensor->regmap, S5K3L6_REG_PLL_PD, 0x01, &ret);
	if (ret)
		goto err_put;

	ret = s5k3l6_write_mode(sensor);
	if (ret)
		goto err_put;

	ret = __v4l2_ctrl_handler_setup(sensor->sd.ctrl_handler);
	if (ret)
		goto err_put;

	cci_write(sensor->regmap, S5K3L6_REG_MODE_SELECT,
		  S5K3L6_MODE_STREAMING, &ret);
	cci_write(sensor->regmap, S5K3L6_REG_PLL_PD, 0x00, &ret);
	if (ret)
		goto err_put;

	return 0;

err_put:
	dev_err(sensor->dev, "启动数据流失败：%d\n", ret);
	pm_runtime_put_autosuspend(sensor->dev);

	return ret;
}

static int s5k3l6_disable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state, u32 pad,
				  u64 streams_mask)
{
	struct s5k3l6 *sensor = to_s5k3l6(sd);
	int ret;

	ret = cci_write(sensor->regmap, S5K3L6_REG_MODE_SELECT,
			S5K3L6_MODE_STANDBY, NULL);
	if (ret)
		dev_err(sensor->dev, "停止数据流失败：%d\n", ret);

	pm_runtime_put_autosuspend(sensor->dev);

	return ret;
}

static int s5k3l6_set_pad_format(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_format *fmt)
{
	struct s5k3l6 *sensor = to_s5k3l6(sd);
	const struct s5k3l6_mode *mode;

	mode = s5k3l6_find_mode(fmt->format.code, fmt->format.width,
				fmt->format.height);
	s5k3l6_fill_format(mode, &fmt->format);

	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE && sensor->mode != mode) {
		sensor->mode = mode;
		s5k3l6_update_controls(sensor, mode);
	}

	*v4l2_subdev_state_get_format(state, 0) = fmt->format;

	return 0;
}

static int s5k3l6_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	static const u32 codes[] = {
		MEDIA_BUS_FMT_SGRBG8_1X8,
		MEDIA_BUS_FMT_SGRBG10_1X10,
	};

	if (code->index >= ARRAY_SIZE(codes))
		return -EINVAL;

	code->code = codes[code->index];

	return 0;
}

static int s5k3l6_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	unsigned int index = 0;
	unsigned int i;

	if (!s5k3l6_code_supported(fse->code))
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(s5k3l6_supported_modes); i++) {
		const struct s5k3l6_mode *mode = &s5k3l6_supported_modes[i];

		if (mode->code != fse->code)
			continue;

		if (index++ != fse->index)
			continue;

		fse->min_width = mode->width;
		fse->max_width = mode->width;
		fse->min_height = mode->height;
		fse->max_height = mode->height;

		return 0;
	}

	return -EINVAL;
}

static int s5k3l6_get_selection(struct v4l2_subdev *sd,
				struct v4l2_subdev_state *state,
				struct v4l2_subdev_selection *sel)
{
	switch (sel->target) {
	case V4L2_SEL_TGT_NATIVE_SIZE:
		sel->r.left = 0;
		sel->r.top = 0;
		sel->r.width = S5K3L6_PIXEL_ARRAY_WIDTH;
		sel->r.height = S5K3L6_PIXEL_ARRAY_HEIGHT;
		return 0;
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP:
		sel->r.left = S5K3L6_ACTIVE_LEFT;
		sel->r.top = S5K3L6_ACTIVE_TOP;
		sel->r.width = S5K3L6_ACTIVE_WIDTH;
		sel->r.height = S5K3L6_ACTIVE_HEIGHT;
		return 0;
	default:
		return -EINVAL;
	}
}

static int s5k3l6_get_mbus_config(struct v4l2_subdev *sd, unsigned int pad,
				  struct v4l2_mbus_config *config)
{
	if (pad)
		return -EINVAL;

	*config = (struct v4l2_mbus_config) {
		.type = V4L2_MBUS_CSI2_DPHY,
	};
	config->bus.mipi_csi2.num_data_lanes = S5K3L6_DATA_LANES;

	return 0;
}

static int s5k3l6_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state)
{
	struct s5k3l6 *sensor = to_s5k3l6(sd);
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_TRY,
		.pad = 0,
		.format = {
			.code = sensor->mode->code,
			.width = sensor->mode->width,
			.height = sensor->mode->height,
		},
	};

	s5k3l6_set_pad_format(sd, state, &fmt);

	return 0;
}

static const struct v4l2_subdev_video_ops s5k3l6_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops s5k3l6_pad_ops = {
	.set_fmt = s5k3l6_set_pad_format,
	.get_fmt = v4l2_subdev_get_fmt,
	.get_selection = s5k3l6_get_selection,
	.get_mbus_config = s5k3l6_get_mbus_config,
	.enum_mbus_code = s5k3l6_enum_mbus_code,
	.enum_frame_size = s5k3l6_enum_frame_size,
	.enable_streams = s5k3l6_enable_streams,
	.disable_streams = s5k3l6_disable_streams,
};

static const struct v4l2_subdev_ops s5k3l6_subdev_ops = {
	.video = &s5k3l6_video_ops,
	.pad = &s5k3l6_pad_ops,
};

static const struct v4l2_subdev_internal_ops s5k3l6_internal_ops = {
	.init_state = s5k3l6_init_state,
};

static const struct media_entity_operations s5k3l6_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static int s5k3l6_check_hwcfg(struct s5k3l6 *sensor)
{
	struct v4l2_fwnode_endpoint ep = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	struct fwnode_handle *ep_node;
	int ret;

	ep_node = fwnode_graph_get_next_endpoint(dev_fwnode(sensor->dev), NULL);
	if (!ep_node)
		return dev_err_probe(sensor->dev, -ENXIO,
				     "找不到传感器端点\n");

	ret = v4l2_fwnode_endpoint_parse(ep_node, &ep);
	fwnode_handle_put(ep_node);
	if (ret)
		return dev_err_probe(sensor->dev, ret, "解析端点失败\n");

	if (ep.bus.mipi_csi2.num_data_lanes != S5K3L6_DATA_LANES)
		return dev_err_probe(sensor->dev, -EINVAL,
				     "不支持的数据 lane 数：%u\n",
				     ep.bus.mipi_csi2.num_data_lanes);

	return 0;
}

static int s5k3l6_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k3l6 *sensor = to_s5k3l6(sd);
	int ret;

	ret = regulator_bulk_enable(S5K3L6_NUM_SUPPLIES, sensor->supplies);
	if (ret)
		return ret;

	usleep_range(1000, 2000);

	ret = clk_prepare_enable(sensor->mclk);
	if (ret)
		goto err_regulators;

	usleep_range(1000, 2000);

	gpiod_set_value_cansleep(sensor->reset_gpio, 0);
	usleep_range(10000, 11000);

	return 0;

err_regulators:
	regulator_bulk_disable(S5K3L6_NUM_SUPPLIES, sensor->supplies);
	return ret;
}

static int s5k3l6_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k3l6 *sensor = to_s5k3l6(sd);

	gpiod_set_value_cansleep(sensor->reset_gpio, 1);
	clk_disable_unprepare(sensor->mclk);

	return regulator_bulk_disable(S5K3L6_NUM_SUPPLIES, sensor->supplies);
}

static int s5k3l6_identify(struct s5k3l6 *sensor)
{
	u64 val;
	int ret;

	ret = cci_read(sensor->regmap, S5K3L6_REG_CHIP_ID, &val, NULL);
	if (ret)
		return dev_err_probe(sensor->dev, ret, "读取芯片 ID 失败\n");

	if (val != S5K3L6_CHIP_ID)
		return dev_err_probe(sensor->dev, -ENODEV,
				     "芯片 ID 不匹配：%#x != %#llx\n",
				     S5K3L6_CHIP_ID, val);

	dev_info(sensor->dev, "检测到 S5K3L6，芯片 ID %#llx\n", val);

	return 0;
}

static const struct dev_pm_ops s5k3l6_pm_ops = {
	SET_RUNTIME_PM_OPS(s5k3l6_power_off, s5k3l6_power_on, NULL)
};

static int s5k3l6_probe(struct i2c_client *client)
{
	struct s5k3l6 *sensor;
	unsigned long freq;
	int i, ret;

	sensor = devm_kzalloc(&client->dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;

	sensor->dev = &client->dev;
	v4l2_i2c_subdev_init(&sensor->sd, client, &s5k3l6_subdev_ops);

	sensor->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(sensor->regmap))
		return dev_err_probe(sensor->dev, PTR_ERR(sensor->regmap),
				     "初始化 CCI 寄存器映射失败\n");

	ret = s5k3l6_check_hwcfg(sensor);
	if (ret)
		return ret;

	sensor->mclk = devm_v4l2_sensor_clk_get(sensor->dev, NULL);
	if (IS_ERR(sensor->mclk))
		return dev_err_probe(sensor->dev, PTR_ERR(sensor->mclk),
				     "获取 MCLK 失败\n");

	freq = clk_get_rate(sensor->mclk);
	if (freq != S5K3L6_MCLK_24MHZ && freq != S5K3L6_MCLK_25MHZ)
		return dev_err_probe(sensor->dev, -EINVAL,
				     "不支持的 MCLK 频率：%lu\n", freq);

	sensor->reset_gpio = devm_gpiod_get_optional(sensor->dev, "reset",
						     GPIOD_OUT_HIGH);
	if (IS_ERR(sensor->reset_gpio))
		return dev_err_probe(sensor->dev, PTR_ERR(sensor->reset_gpio),
				     "获取复位 GPIO 失败\n");

	for (i = 0; i < S5K3L6_NUM_SUPPLIES; i++)
		sensor->supplies[i].supply = s5k3l6_supply_names[i];

	ret = devm_regulator_bulk_get(sensor->dev, S5K3L6_NUM_SUPPLIES,
				      sensor->supplies);
	if (ret)
		return dev_err_probe(sensor->dev, ret, "获取稳压器失败\n");

	ret = s5k3l6_power_on(sensor->dev);
	if (ret)
		return dev_err_probe(sensor->dev, ret, "上电失败\n");

	ret = s5k3l6_identify(sensor);
	if (ret)
		goto err_power_off;

	sensor->mode = &s5k3l6_supported_modes[0];
	ret = s5k3l6_init_controls(sensor);
	if (ret)
		goto err_power_off;

	sensor->sd.state_lock = sensor->ctrl_handler.lock;
	sensor->sd.internal_ops = &s5k3l6_internal_ops;
	sensor->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	sensor->sd.entity.ops = &s5k3l6_entity_ops;
	sensor->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&sensor->sd.entity, 1, &sensor->pad);
	if (ret)
		goto err_ctrls;

	ret = v4l2_subdev_init_finalize(&sensor->sd);
	if (ret)
		goto err_entity;

	pm_runtime_set_active(sensor->dev);
	pm_runtime_enable(sensor->dev);

	ret = v4l2_async_register_subdev_sensor(&sensor->sd);
	if (ret)
		goto err_runtime_pm;

	pm_runtime_set_autosuspend_delay(sensor->dev, 1000);
	pm_runtime_use_autosuspend(sensor->dev);
	pm_runtime_idle(sensor->dev);

	return 0;

err_runtime_pm:
	v4l2_subdev_cleanup(&sensor->sd);
	pm_runtime_disable(sensor->dev);
	pm_runtime_set_suspended(sensor->dev);

err_entity:
	media_entity_cleanup(&sensor->sd.entity);

err_ctrls:
	v4l2_ctrl_handler_free(sensor->sd.ctrl_handler);

err_power_off:
	s5k3l6_power_off(sensor->dev);

	return ret;
}

static void s5k3l6_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct s5k3l6 *sensor = to_s5k3l6(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(sd->ctrl_handler);
	pm_runtime_disable(sensor->dev);

	if (!pm_runtime_status_suspended(sensor->dev)) {
		s5k3l6_power_off(sensor->dev);
		pm_runtime_set_suspended(sensor->dev);
	}
}

static const struct of_device_id s5k3l6_of_match[] = {
	{ .compatible = "samsung,s5k3l6" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, s5k3l6_of_match);

static struct i2c_driver s5k3l6_i2c_driver = {
	.driver = {
		.name = "s5k3l6",
		.pm = pm_ptr(&s5k3l6_pm_ops),
		.of_match_table = s5k3l6_of_match,
	},
	.probe = s5k3l6_probe,
	.remove = s5k3l6_remove,
};

module_i2c_driver(s5k3l6_i2c_driver);

MODULE_DESCRIPTION("Samsung S5K3L6 图像传感器驱动");
MODULE_LICENSE("GPL");
