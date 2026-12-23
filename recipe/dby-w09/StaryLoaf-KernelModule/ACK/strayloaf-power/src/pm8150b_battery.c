// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#define SMB5_CHGR_BASE		0x1000
#define SMB5_DCDC_BASE		0x1100
#define SMB5_USBIN_BASE		0x1300
#define SMB5_DCIN_BASE		0x1400
#define SMB5_MISC_BASE		0x1600

#define CHGR_STATUS_1		(SMB5_CHGR_BASE + 0x06)
#define CHGR_STATUS_7		(SMB5_CHGR_BASE + 0x0d)
#define CHGR_ENABLE_CMD		(SMB5_CHGR_BASE + 0x42)
#define DCDC_POWER_PATH		(SMB5_DCDC_BASE + 0x0b)
#define USBIN_INT_RT_STS	(SMB5_USBIN_BASE + 0x10)
#define DCIN_INT_RT_STS		(SMB5_DCIN_BASE + 0x10)

#define BARK_BITE_WDOG_PET_REG	(SMB5_MISC_BASE + 0x43)
#define BARK_BITE_WDOG_PET_BIT	BIT(0)
/* PMIC bark/bite 看门狗要求周期性 PET，5000ms 间隔必须短于硬件超时窗口 */
#define WDOG_PET_INTERVAL_MS	5000

#define CHGR_STATUS_MASK	GENMASK(2, 0)
#define CHGR_INHIBIT_CHARGE	0
#define CHGR_PRE_CHARGE		2
#define CHGR_FULLON_CHARGE	3
#define CHGR_TAPER_CHARGE	4
#define CHGR_TERMINATE_CHARGE	5
#define CHGR_PAUSE_CHARGE	6
#define CHGR_DISABLE_CHARGE	7

#define USBIN_PLUGIN_BIT	BIT(4)
#define DCIN_PLUGIN_BIT		BIT(4)
#define USE_USBIN_BIT		BIT(4)
#define USE_DCIN_BIT		BIT(3)
#define CHG_ENABLE_BIT		BIT(0)

#define BAT_TEMP_TOO_HOT_BIT	BIT(3)
#define BAT_TEMP_TOO_COLD_BIT	BIT(2)

#define FG_SOC_BASE		0x4000
#define FG_INFO_BASE		0x4100
#define FG_RRADC_BASE		0x4200

#define FG_SOC_INT_RT_STS	(FG_SOC_BASE + 0x10)
#define FG_SOC_EN_CTL		(FG_SOC_BASE + 0x46)
#define FG_SOC_MONOTONIC_LO	(FG_SOC_BASE + 0x09)
#define FG_SOC_MONOTONIC_HI	(FG_SOC_BASE + 0x0a)
#define FG_SOC_READY_BIT	BIT(1)
#define FG_ALG_EN_BIT		BIT(7)

#define FG_INFO_VBAT_LSB	(FG_INFO_BASE + 0xa0)
#define FG_INFO_VBAT_MSB	(FG_INFO_BASE + 0xa1)
#define FG_INFO_IBAT_LSB	(FG_INFO_BASE + 0xa2)
#define FG_INFO_IBAT_MSB	(FG_INFO_BASE + 0xa3)
#define FG_INFO_VBAT_CP_LSB	(FG_INFO_BASE + 0xa6)
#define FG_INFO_VBAT_CP_MSB	(FG_INFO_BASE + 0xa7)
#define FG_INFO_IBAT_CP_LSB	(FG_INFO_BASE + 0xa8)
#define FG_INFO_IBAT_CP_MSB	(FG_INFO_BASE + 0xa9)

/* FG 原始码 LSB 权重分子放大 1000 倍后输出微伏与微安 */
#define FG_VBAT_NUMR		122070
#define FG_IBAT_NUMR		488281

#define FG_RRADC_INT_RT_STS	(FG_RRADC_BASE + 0x10)
#define RRADC_BATT_MISSING_BIT	BIT(0)

#define FG_MEM_IF_BASE		0x4300
#define FG_MEM_INTF_CFG		(FG_MEM_IF_BASE + 0x50)
#define FG_MEM_ACCESS_REQ	BIT(7)
#define FG_MEM_IACS_SLCT	BIT(5)
#define FG_IMA_CTL		(FG_MEM_IF_BASE + 0x51)
#define FG_IMA_CTL_MASK		GENMASK(7, 6)
#define FG_IMA_OPR_STS		(FG_MEM_IF_BASE + 0x54)
#define FG_IMA_IACS_RDY		BIT(1)
#define FG_IMA_EXP_STS		(FG_MEM_IF_BASE + 0x55)
#define FG_IMA_ADDR_LSB		(FG_MEM_IF_BASE + 0x61)
#define FG_IMA_ADDR_MSB		(FG_MEM_IF_BASE + 0x62)
#define FG_IMA_RD_DATA0		(FG_MEM_IF_BASE + 0x67)
#define FG_IMA_RD_DATA1		(FG_MEM_IF_BASE + 0x68)
#define FG_IMA_BYTE_EN		(FG_MEM_IF_BASE + 0x60)
#define FG_IMA_WR_DATA0		(FG_MEM_IF_BASE + 0x63)
#define FG_IMA_WR_DATA1		(FG_MEM_IF_BASE + 0x64)
#define FG_IMA_WR_EN		BIT(6)

#define FG_RRADC_BATT_THERM_CFG1	(FG_RRADC_BASE + 0x81)
#define FG_RRADC_BATT_THERM_FREQ	(FG_RRADC_BASE + 0x82)
#define FG_RRADC_PULL_UP_MASK		GENMASK(1, 0)
#define FG_RRADC_PULL_UP_30K		1
#define FG_RRADC_THERM_FREQ		8

#define FG_SRAM_BATT_THERM_CONFIG	3
#define FG_SRAM_BATT_THERM_COEFF	4
#define FG_SRAM_BATT_TEMP		328
#define FG_THERM_CENTER_OFFSET		1
#define FG_THERM_NUM_COEFFS		5

#define FG_SOC_RAW_MAX		255

#define BATT_NOMINAL_MV		3870
#define BATT_MAX_MV		4400
#define BATT_MIN_MV		3400
#define BATT_CHARGE_FULL_UAH	7150000

struct pm8150b_battery {
	struct device *dev;
	struct regmap *regmap;
	struct iio_channel *vbat_chan;
	struct iio_channel *batt_therm_chan;
	struct power_supply *battery_psy;
	struct power_supply *usb_psy;
	/* ima_lock 串行化 FG SRAM 的 IMA 访问，硬件同期仅接受单一请求者 */
	struct mutex ima_lock;
	struct delayed_work wdog_work;
	u32 therm_coeffs[FG_THERM_NUM_COEFFS];
	u32 therm_center_offset;
	u32 *therm_ir;
	int therm_ir_len;
};

static const struct {
	int voltage_uv;
	int capacity;
} pm8150b_voltage_curve[] = {
	{ 4400000, 100 },
	{ 4300000, 97 },
	{ 4200000, 93 },
	{ 4100000, 87 },
	{ 4000000, 80 },
	{ 3900000, 70 },
	{ 3830000, 60 },
	{ 3760000, 50 },
	{ 3690000, 40 },
	{ 3610000, 29 },
	{ 3530000, 18 },
	{ 3450000, 9 },
	{ 3400000, 3 },
	{ 3300000, 0 },
};

static int pm8150b_read(struct pm8150b_battery *batt, u32 reg, unsigned int *val)
{
	return regmap_read(batt->regmap, reg, val);
}

/* IACS_RDY 标志 SRAM 访问权移交，操作结束必须清除 FG_MEM_ACCESS_REQ 归还访问权 */
static int pm8150b_ima_wait_ready(struct pm8150b_battery *batt)
{
	unsigned int val;
	int i, ret;

	for (i = 0; i < 50; i++) {
		ret = pm8150b_read(batt, FG_IMA_OPR_STS, &val);
		if (ret)
			return ret;
		if (val & FG_IMA_IACS_RDY)
			return 0;
		usleep_range(3000, 3500);
	}

	return -ETIMEDOUT;
}

static int pm8150b_ima_read_word(struct pm8150b_battery *batt, u16 word,
				 u16 *value)
{
	unsigned int val, lo, hi;
	int i, ret;

	mutex_lock(&batt->ima_lock);

	for (i = 0; i < 8; i++) {
		ret = pm8150b_read(batt, FG_MEM_INTF_CFG, &val);
		if (ret)
			goto out;
		if (!(val & FG_MEM_ACCESS_REQ))
			break;
		usleep_range(2000, 2500);
	}
	if (i == 8) {
		ret = -EBUSY;
		goto out;
	}

	ret = regmap_write(batt->regmap, FG_MEM_INTF_CFG,
			   FG_MEM_ACCESS_REQ | FG_MEM_IACS_SLCT);
	if (ret)
		goto out;

	ret = regmap_update_bits(batt->regmap, FG_IMA_CTL, FG_IMA_CTL_MASK, 0);
	if (ret)
		goto release;

	ret = pm8150b_ima_wait_ready(batt);
	if (ret)
		goto release;

	ret = regmap_write(batt->regmap, FG_IMA_ADDR_LSB, word & 0xff);
	if (ret)
		goto release;
	ret = regmap_write(batt->regmap, FG_IMA_ADDR_MSB, word >> 8);
	if (ret)
		goto release;

	ret = pm8150b_ima_wait_ready(batt);
	if (ret)
		goto release;

	ret = pm8150b_read(batt, FG_IMA_RD_DATA0, &lo);
	if (ret)
		goto release;
	ret = pm8150b_read(batt, FG_IMA_RD_DATA1, &hi);
	if (ret)
		goto release;

	ret = pm8150b_read(batt, FG_IMA_EXP_STS, &val);
	if (ret)
		goto release;
	if (val) {
		dev_warn_ratelimited(batt->dev, "IMA read error: 0x%02x\n", val);
		ret = -EIO;
		goto release;
	}

	*value = lo | (hi << 8);
	ret = 0;

release:
	regmap_write(batt->regmap, FG_MEM_INTF_CFG, 0);
out:
	mutex_unlock(&batt->ima_lock);
	return ret;
}

static int pm8150b_ima_write_word(struct pm8150b_battery *batt, u16 word,
				  u8 offset, const u8 *data, size_t len)
{
	unsigned int val;
	u8 byte_en = 0;
	size_t i;
	int ret;

	if (offset + len > 2)
		return -EINVAL;

	mutex_lock(&batt->ima_lock);

	for (i = 0; i < 8; i++) {
		ret = pm8150b_read(batt, FG_MEM_INTF_CFG, &val);
		if (ret)
			goto out;
		if (!(val & FG_MEM_ACCESS_REQ))
			break;
		usleep_range(2000, 2500);
	}
	if (i == 8) {
		ret = -EBUSY;
		goto out;
	}

	ret = regmap_write(batt->regmap, FG_MEM_INTF_CFG,
			   FG_MEM_ACCESS_REQ | FG_MEM_IACS_SLCT);
	if (ret)
		goto out;

	ret = regmap_update_bits(batt->regmap, FG_IMA_CTL, FG_IMA_CTL_MASK,
				 FG_IMA_WR_EN);
	if (ret)
		goto release;

	ret = pm8150b_ima_wait_ready(batt);
	if (ret)
		goto release;

	ret = regmap_write(batt->regmap, FG_IMA_ADDR_LSB, word & 0xff);
	if (ret)
		goto release;
	ret = regmap_write(batt->regmap, FG_IMA_ADDR_MSB, word >> 8);
	if (ret)
		goto release;

	for (i = 0; i < len; i++)
		byte_en |= BIT(offset + i);
	ret = regmap_write(batt->regmap, FG_IMA_BYTE_EN, byte_en);
	if (ret)
		goto release;

	for (i = 0; i < len; i++) {
		ret = regmap_write(batt->regmap, FG_IMA_WR_DATA0 + offset + i,
				   data[i]);
		if (ret)
			goto release;
	}
	if (!(byte_en & BIT(1))) {
		ret = regmap_write(batt->regmap, FG_IMA_WR_DATA1, 0);
		if (ret)
			goto release;
	}

	ret = pm8150b_ima_wait_ready(batt);
	if (ret)
		goto release;

	ret = pm8150b_read(batt, FG_IMA_EXP_STS, &val);
	if (ret)
		goto release;
	if (val) {
		dev_warn_ratelimited(batt->dev, "IMA write error: 0x%02x\n", val);
		ret = -EIO;
		goto release;
	}

release:
	regmap_write(batt->regmap, FG_MEM_INTF_CFG, 0);
out:
	mutex_unlock(&batt->ima_lock);
	return ret;
}

/* 数据寄存器与影子副本一致才构成同次采样，避免固件更新中途读到混合值 */
static int pm8150b_read_shadowed_u16(struct pm8150b_battery *batt,
				     u32 lsb_reg, u32 msb_reg,
				     u32 cp_lsb_reg, u32 cp_msb_reg,
				     u16 *value)
{
	unsigned int lsb, msb, cp_lsb, cp_msb;
	int i, ret;

	for (i = 0; i < 3; i++) {
		ret = pm8150b_read(batt, lsb_reg, &lsb);
		if (ret)
			return ret;
		ret = pm8150b_read(batt, msb_reg, &msb);
		if (ret)
			return ret;
		ret = pm8150b_read(batt, cp_lsb_reg, &cp_lsb);
		if (ret)
			return ret;
		ret = pm8150b_read(batt, cp_msb_reg, &cp_msb);
		if (ret)
			return ret;

		if (lsb == cp_lsb && msb == cp_msb) {
			*value = (msb << 8) | lsb;
			return 0;
		}
	}

	return -EIO;
}

static int pm8150b_read_voltage_uv(struct pm8150b_battery *batt, int *voltage_uv)
{
	u16 raw;
	int ret, val;

	ret = pm8150b_read_shadowed_u16(batt, FG_INFO_VBAT_LSB,
					FG_INFO_VBAT_MSB, FG_INFO_VBAT_CP_LSB,
					FG_INFO_VBAT_CP_MSB, &raw);
	if (!ret) {
		*voltage_uv = div_u64((u64)raw * FG_VBAT_NUMR, 1000);
		return 0;
	}

	ret = iio_read_channel_processed(batt->vbat_chan, &val);
	if (ret < 0)
		return ret;

	*voltage_uv = val;
	return 0;
}

static int pm8150b_read_current_ua(struct pm8150b_battery *batt, int *current_ua)
{
	u16 raw;
	int ret;

	ret = pm8150b_read_shadowed_u16(batt, FG_INFO_IBAT_LSB,
					FG_INFO_IBAT_MSB, FG_INFO_IBAT_CP_LSB,
					FG_INFO_IBAT_CP_MSB, &raw);
	if (ret)
		return ret;

	*current_ua = -div_s64((s64)(s16)raw * FG_IBAT_NUMR, 1000);
	return 0;
}

static int pm8150b_voltage_to_capacity(int voltage_uv)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(pm8150b_voltage_curve); i++) {
		if (voltage_uv >= pm8150b_voltage_curve[i].voltage_uv)
			return pm8150b_voltage_curve[i].capacity;
	}

	return 0;
}

/* MONOTONIC_LO 与 HI 一致才构成同次 SOC 采样；算法标志缺席时改用电压曲线估算容量 */
static int pm8150b_read_fg_soc(struct pm8150b_battery *batt, int *soc)
{
	unsigned int int_sts, en_ctl;
	unsigned int lo, hi;
	int i, ret;

	ret = pm8150b_read(batt, FG_SOC_INT_RT_STS, &int_sts);
	if (ret)
		return ret;

	ret = pm8150b_read(batt, FG_SOC_EN_CTL, &en_ctl);
	if (ret)
		return ret;

	if (!(int_sts & FG_SOC_READY_BIT) && !(en_ctl & FG_ALG_EN_BIT))
		return -ENODATA;

	for (i = 0; i < 3; i++) {
		ret = pm8150b_read(batt, FG_SOC_MONOTONIC_LO, &lo);
		if (ret)
			return ret;
		ret = pm8150b_read(batt, FG_SOC_MONOTONIC_HI, &hi);
		if (ret)
			return ret;

		if (lo == hi) {
			*soc = DIV_ROUND_CLOSEST(lo * 100, FG_SOC_RAW_MAX);
			return 0;
		}
	}

	return -EIO;
}

static int pm8150b_read_capacity(struct pm8150b_battery *batt, int *capacity)
{
	int voltage_uv;
	int soc;
	int ret;

	ret = pm8150b_read_fg_soc(batt, &soc);
	if (!ret) {
		*capacity = clamp(soc, 0, 100);
		return 0;
	}

	ret = pm8150b_read_voltage_uv(batt, &voltage_uv);
	if (ret)
		return ret;

	*capacity = pm8150b_voltage_to_capacity(voltage_uv);
	return 0;
}

static int pm8150b_input_present(struct pm8150b_battery *batt, bool *present)
{
	unsigned int usbin, dcin, path;
	int ret;

	ret = pm8150b_read(batt, USBIN_INT_RT_STS, &usbin);
	if (ret)
		return ret;
	ret = pm8150b_read(batt, DCIN_INT_RT_STS, &dcin);
	if (ret)
		return ret;
	ret = pm8150b_read(batt, DCDC_POWER_PATH, &path);
	if (ret)
		return ret;

	*present = (usbin & USBIN_PLUGIN_BIT) || (dcin & DCIN_PLUGIN_BIT) ||
		   (path & (USE_USBIN_BIT | USE_DCIN_BIT));
	return 0;
}

static const struct {
	int mv;
	int tenths;
} pm8150b_therm_curve[] = {
	{ 1626, -400 }, { 1600, -380 }, { 1573, -360 }, { 1545, -340 },
	{ 1514, -320 }, { 1483, -300 }, { 1449, -280 }, { 1414, -260 },
	{ 1378, -240 }, { 1341, -220 }, { 1302, -200 }, { 1263, -180 },
	{ 1223, -160 }, { 1182, -140 }, { 1141, -120 }, { 1099, -100 },
	{ 1057, -80 }, { 1015, -60 }, { 974, -40 }, { 933, -20 },
	{ 892, 0 }, { 852, 20 }, { 813, 40 }, { 775, 60 },
	{ 737, 80 }, { 701, 100 }, { 666, 120 }, { 632, 140 },
	{ 600, 160 }, { 568, 180 }, { 538, 200 }, { 510, 220 },
	{ 482, 240 }, { 456, 260 }, { 431, 280 }, { 407, 300 },
	{ 384, 320 }, { 363, 340 }, { 343, 360 }, { 323, 380 },
	{ 305, 400 }, { 288, 420 }, { 272, 440 }, { 256, 460 },
	{ 242, 480 }, { 228, 500 }, { 216, 520 }, { 203, 540 },
	{ 192, 560 }, { 181, 580 }, { 171, 600 }, { 162, 620 },
	{ 153, 640 }, { 145, 660 }, { 137, 680 }, { 130, 700 },
	{ 123, 720 }, { 116, 740 }, { 110, 760 }, { 104, 780 },
	{ 99, 800 }, { 94, 820 }, { 89, 840 }, { 84, 860 },
	{ 80, 880 }, { 76, 900 }, { 72, 920 }, { 69, 940 },
	{ 65, 960 }, { 62, 980 },
};

static int pm8150b_therm_mv_to_tenths(int mv)
{
	const size_t n = ARRAY_SIZE(pm8150b_therm_curve);
	size_t i = 0;

	while (i < n && pm8150b_therm_curve[i].mv > mv)
		i++;

	if (i == 0)
		return pm8150b_therm_curve[0].tenths;
	if (i == n)
		return pm8150b_therm_curve[n - 1].tenths;

	return pm8150b_therm_curve[i - 1].tenths +
	       (pm8150b_therm_curve[i].tenths - pm8150b_therm_curve[i - 1].tenths) *
	       (mv - pm8150b_therm_curve[i - 1].mv) /
	       (pm8150b_therm_curve[i].mv - pm8150b_therm_curve[i - 1].mv);
}

static int pm8150b_compensate_ir(struct pm8150b_battery *batt, int *temp)
{
	int current_ua, i, ret;
	bool input;

	ret = pm8150b_input_present(batt, &input);
	if (ret || !input)
		return ret;

	ret = pm8150b_read_current_ua(batt, &current_ua);
	if (ret)
		return ret;

	for (i = 0; i + 1 < batt->therm_ir_len; i += 2) {
		if (-current_ua > (int)batt->therm_ir[i] * 1000) {
			*temp += batt->therm_ir[i + 1];
			break;
		}
	}

	return 0;
}

/* SRAM 温度码采用 10 位有符号格式，40 LSB 对应 1 摄氏度，换算输出十分之一摄氏度 */
static int pm8150b_read_fg_temperature(struct pm8150b_battery *batt, int *temp)
{
	u16 raw;
	int ret;

	ret = pm8150b_ima_read_word(batt, FG_SRAM_BATT_TEMP, &raw);
	if (ret)
		return ret;

	*temp = sign_extend32(raw, 9) * 100 / 40;
	return 0;
}

static int pm8150b_read_temperature(struct pm8150b_battery *batt, int *temp)
{
	int voltage_uv, fg_temp, ret;

	ret = iio_read_channel_processed(batt->batt_therm_chan, &voltage_uv);
	if (ret)
		return ret;

	*temp = pm8150b_therm_mv_to_tenths(voltage_uv / 1000);

	if (!pm8150b_read_fg_temperature(batt, &fg_temp))
		dev_dbg(batt->dev, "电池温度：VADC %d.%d，FG %d.%d\n",
			*temp / 10, *temp % 10, fg_temp / 10, fg_temp % 10);

	return pm8150b_compensate_ir(batt, temp);
}

static int pm8150b_program_therm(struct pm8150b_battery *batt)
{
	u8 center = batt->therm_center_offset;
	int i, ret;

	for (i = 0; i < FG_THERM_NUM_COEFFS; i++) {
		u8 coeff[2] = { batt->therm_coeffs[i] & 0xff,
				batt->therm_coeffs[i] >> 8 };

		ret = pm8150b_ima_write_word(batt, FG_SRAM_BATT_THERM_COEFF + i,
					     0, coeff, sizeof(coeff));
		if (ret)
			return ret;
	}

	ret = pm8150b_ima_write_word(batt, FG_SRAM_BATT_THERM_CONFIG,
				     FG_THERM_CENTER_OFFSET, &center, 1);
	if (ret)
		return ret;

	ret = regmap_update_bits(batt->regmap, FG_RRADC_BATT_THERM_CFG1,
				 FG_RRADC_PULL_UP_MASK, FG_RRADC_PULL_UP_30K);
	if (ret)
		return ret;

	return regmap_write(batt->regmap, FG_RRADC_BATT_THERM_FREQ,
			    FG_RRADC_THERM_FREQ);
}

static bool pm8150b_supplier_fast_charge(struct pm8150b_battery *batt)
{
	struct power_supply *psy;
	union power_supply_propval val;
	bool fast = false;

	if (!batt->battery_psy)
		return false;
	psy = power_supply_get_by_name("pm8150b-fast-charge");
	if (!psy)
		return false;
	if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_CHARGE_TYPE,
				       &val) &&
	    val.intval == POWER_SUPPLY_CHARGE_TYPE_FAST)
		fast = true;
	power_supply_put(psy);
	return fast;
}

static int pm8150b_get_status(struct pm8150b_battery *batt)
{
	unsigned int chgr_status, chgr_enable;
	int capacity;
	bool input;
	int ret;

	if (pm8150b_supplier_fast_charge(batt)) {
		if (pm8150b_read_capacity(batt, &capacity))
			return POWER_SUPPLY_STATUS_UNKNOWN;
		return capacity >= 99 ? POWER_SUPPLY_STATUS_FULL :
				POWER_SUPPLY_STATUS_CHARGING;
	}

	ret = pm8150b_input_present(batt, &input);
	if (ret)
		return POWER_SUPPLY_STATUS_UNKNOWN;

	ret = pm8150b_read(batt, CHGR_STATUS_1, &chgr_status);
	if (ret)
		return POWER_SUPPLY_STATUS_UNKNOWN;

	ret = pm8150b_read(batt, CHGR_ENABLE_CMD, &chgr_enable);
	if (ret)
		return POWER_SUPPLY_STATUS_UNKNOWN;

	if (!input)
		return POWER_SUPPLY_STATUS_DISCHARGING;

	if (!(chgr_enable & CHG_ENABLE_BIT))
		return POWER_SUPPLY_STATUS_NOT_CHARGING;

	switch (chgr_status & CHGR_STATUS_MASK) {
	case CHGR_PRE_CHARGE:
	case CHGR_FULLON_CHARGE:
	case CHGR_TAPER_CHARGE:
		return POWER_SUPPLY_STATUS_CHARGING;
	case CHGR_INHIBIT_CHARGE:
	case CHGR_TERMINATE_CHARGE:
	case CHGR_PAUSE_CHARGE:
	case CHGR_DISABLE_CHARGE:
		if (pm8150b_read_capacity(batt, &capacity))
			return POWER_SUPPLY_STATUS_NOT_CHARGING;
		return capacity >= 99 ? POWER_SUPPLY_STATUS_FULL :
					POWER_SUPPLY_STATUS_NOT_CHARGING;
	default:
		return POWER_SUPPLY_STATUS_NOT_CHARGING;
	}
}

static int pm8150b_get_health(struct pm8150b_battery *batt)
{
	unsigned int status7;
	int temp, ret;

	ret = pm8150b_read_temperature(batt, &temp);
	if (!ret) {
		if (temp >= 600)
			return POWER_SUPPLY_HEALTH_OVERHEAT;
		if (temp <= -50)
			return POWER_SUPPLY_HEALTH_COLD;
		if (temp >= 450)
			return POWER_SUPPLY_HEALTH_WARM;
		if (temp <= 100)
			return POWER_SUPPLY_HEALTH_COOL;
	}

	ret = pm8150b_read(batt, CHGR_STATUS_7, &status7);
	if (ret)
		return POWER_SUPPLY_HEALTH_UNKNOWN;

	if (status7 & BAT_TEMP_TOO_HOT_BIT)
		return POWER_SUPPLY_HEALTH_OVERHEAT;
	if (status7 & BAT_TEMP_TOO_COLD_BIT)
		return POWER_SUPPLY_HEALTH_COLD;

	return POWER_SUPPLY_HEALTH_GOOD;
}


static int pm8150b_battery_get_property(struct power_supply *psy,
					enum power_supply_property psp,
					union power_supply_propval *val)
{
	struct pm8150b_battery *batt = power_supply_get_drvdata(psy);
	unsigned int reg;
	int capacity, voltage_uv, current_ua, temp;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = pm8150b_get_status(batt);
		return 0;
	case POWER_SUPPLY_PROP_PRESENT:
		ret = pm8150b_read(batt, FG_RRADC_INT_RT_STS, &reg);
		if (ret)
			return ret;
		val->intval = !(reg & RRADC_BATT_MISSING_BIT);
		return 0;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		ret = pm8150b_read_capacity(batt, &capacity);
		if (ret)
			return ret;
		val->intval = capacity;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		ret = pm8150b_read_voltage_uv(batt, &voltage_uv);
		if (ret)
			return ret;
		val->intval = voltage_uv;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		ret = pm8150b_read_current_ua(batt, &current_ua);
		if (ret)
			return ret;
		val->intval = current_ua;
		return 0;
	case POWER_SUPPLY_PROP_POWER_NOW:
		ret = pm8150b_read_current_ua(batt, &current_ua);
		if (ret)
			return ret;
		ret = pm8150b_read_voltage_uv(batt, &voltage_uv);
		if (ret)
			return ret;
		val->intval = div_s64((s64)current_ua * voltage_uv, 1000000);
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		val->intval = BATT_MIN_MV * 1000;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		val->intval = BATT_MAX_MV * 1000;
		return 0;
	case POWER_SUPPLY_PROP_TEMP:
		ret = pm8150b_read_temperature(batt, &temp);
		if (ret)
			return ret;
		val->intval = temp;
		return 0;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = pm8150b_get_health(batt);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = BATT_CHARGE_FULL_UAH;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		val->intval = BATT_CHARGE_FULL_UAH;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		ret = pm8150b_read_capacity(batt, &capacity);
		if (ret)
			return ret;
		val->intval = DIV_ROUND_CLOSEST(BATT_CHARGE_FULL_UAH * capacity,
						100);
		return 0;
	case POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN:
	case POWER_SUPPLY_PROP_ENERGY_FULL:
		val->intval = DIV_ROUND_CLOSEST_ULL((u64)BATT_CHARGE_FULL_UAH *
						    BATT_NOMINAL_MV, 1000);
		return 0;
	case POWER_SUPPLY_PROP_ENERGY_NOW:
		ret = pm8150b_read_capacity(batt, &capacity);
		if (ret)
			return ret;
		val->intval = DIV_ROUND_CLOSEST_ULL((u64)BATT_CHARGE_FULL_UAH *
						    BATT_NOMINAL_MV * capacity,
						    100000);
		return 0;
	default:
		return -EINVAL;
	}
}

static int pm8150b_usb_get_property(struct power_supply *psy,
				    enum power_supply_property psp,
				    union power_supply_propval *val)
{
	struct pm8150b_battery *batt = power_supply_get_drvdata(psy);
	bool input;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
	case POWER_SUPPLY_PROP_PRESENT:
		if (pm8150b_supplier_fast_charge(batt)) {
			val->intval = 1;
			return 0;
		}
		ret = pm8150b_input_present(batt, &input);
		if (ret)
			return ret;
		val->intval = input;
		return 0;
	default:
		return -EINVAL;
	}
}

static enum power_supply_property pm8150b_battery_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_POWER_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN,
	POWER_SUPPLY_PROP_ENERGY_FULL,
	POWER_SUPPLY_PROP_ENERGY_NOW,
};

static enum power_supply_property pm8150b_usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_PRESENT,
};

static const struct power_supply_desc pm8150b_battery_desc = {
	.name			= "battery",
	.type			= POWER_SUPPLY_TYPE_BATTERY,
	.properties		= pm8150b_battery_props,
	.num_properties		= ARRAY_SIZE(pm8150b_battery_props),
	.get_property		= pm8150b_battery_get_property,
};

static const struct power_supply_desc pm8150b_usb_desc = {
	.name			= "usb",
	.type			= POWER_SUPPLY_TYPE_USB,
	.properties		= pm8150b_usb_props,
	.num_properties		= ARRAY_SIZE(pm8150b_usb_props),
	.get_property		= pm8150b_usb_get_property,
};

static irqreturn_t pm8150b_input_isr(int irq, void *data)
{
	struct pm8150b_battery *batt = data;

	power_supply_changed(batt->usb_psy);
	power_supply_changed(batt->battery_psy);
	return IRQ_HANDLED;
}

static const char *const pm8150b_input_irqs[] = {
	"usbin-plugin",
	"dc-in",
};

static void pm8150b_pet_wdog(struct pm8150b_battery *batt)
{
	int ret;

	ret = regmap_write(batt->regmap, BARK_BITE_WDOG_PET_REG,
			   BARK_BITE_WDOG_PET_BIT);
	if (ret)
		dev_err_ratelimited(batt->dev, "写入看门狗 PET 失败：%d\n", ret);
}

/* 固件或硬件可能清除充电使能位，喂狗周期承担该位恢复 */
static void pm8150b_ensure_charging(struct pm8150b_battery *batt)
{
	unsigned int val;
	int ret;

	ret = pm8150b_read(batt, CHGR_ENABLE_CMD, &val);
	if (ret) {
		dev_err_ratelimited(batt->dev, "读取充电使能失败：%d\n", ret);
		return;
	}
	if (val & CHG_ENABLE_BIT)
		return;

	ret = regmap_update_bits(batt->regmap, CHGR_ENABLE_CMD, CHG_ENABLE_BIT,
				 CHG_ENABLE_BIT);
	if (ret)
		dev_err_ratelimited(batt->dev, "打开充电使能失败：%d\n", ret);
}

static void pm8150b_wdog_work(struct work_struct *work)
{
	struct pm8150b_battery *batt =
		container_of(work, struct pm8150b_battery, wdog_work.work);

	pm8150b_pet_wdog(batt);
	pm8150b_ensure_charging(batt);
	schedule_delayed_work(&batt->wdog_work,
			      msecs_to_jiffies(WDOG_PET_INTERVAL_MS));
}

static int pm8150b_parse_therm_dt(struct pm8150b_battery *batt)
{
	struct device *dev = batt->dev;
	u32 pull_up_kohm;
	int ret, len;

	ret = of_property_read_u32_array(dev->of_node, "qcom,therm-coefficients",
					 batt->therm_coeffs,
					 FG_THERM_NUM_COEFFS);
	if (ret)
		return dev_err_probe(dev, ret,
				     "缺少 qcom,therm-coefficients\n");

	ret = of_property_read_u32(dev->of_node, "qcom,therm-center-offset",
				   &batt->therm_center_offset);
	if (ret)
		return dev_err_probe(dev, ret,
				     "缺少 qcom,therm-center-offset\n");

	ret = of_property_read_u32(dev->of_node, "qcom,therm-pull-up",
				   &pull_up_kohm);
	if (ret)
		return dev_err_probe(dev, ret, "缺少 qcom,therm-pull-up\n");
	if (pull_up_kohm != 30)
		return dev_err_probe(dev, -EINVAL,
				     "qcom,therm-pull-up 只实现了 30k\n");

	len = of_property_count_u32_elems(dev->of_node,
					  "qcom,fg-temp-ir-for-current");
	if (len <= 0 || len % 2)
		return dev_err_probe(dev, len < 0 ? len : -EINVAL,
				     "qcom,fg-temp-ir-for-current 需为成对列表\n");

	batt->therm_ir = devm_kmalloc_array(dev, len, sizeof(*batt->therm_ir),
					    GFP_KERNEL);
	if (!batt->therm_ir)
		return -ENOMEM;

	ret = of_property_read_u32_array(dev->of_node,
					 "qcom,fg-temp-ir-for-current",
					 batt->therm_ir, len);
	if (ret)
		return dev_err_probe(dev, ret,
				     "读取 qcom,fg-temp-ir-for-current 失败\n");

	batt->therm_ir_len = len;
	return 0;
}

static int pm8150b_battery_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config psy_cfg = { };
	struct pm8150b_battery *batt;
	int i, ret;

	batt = devm_kzalloc(dev, sizeof(*batt), GFP_KERNEL);
	if (!batt)
		return -ENOMEM;

	batt->dev = dev;
	platform_set_drvdata(pdev, batt);
	mutex_init(&batt->ima_lock);
	batt->regmap = dev_get_regmap(dev->parent, NULL);
	if (!batt->regmap)
		return dev_err_probe(dev, -ENODEV, "parent device has no regmap\n");

	batt->vbat_chan = devm_iio_channel_get(dev, "vbat");
	if (IS_ERR(batt->vbat_chan))
		return dev_err_probe(dev, PTR_ERR(batt->vbat_chan),
				     "cannot get vbat channel\n");

	batt->batt_therm_chan = devm_iio_channel_get(dev, "batt_therm");
	if (IS_ERR(batt->batt_therm_chan))
		return dev_err_probe(dev, PTR_ERR(batt->batt_therm_chan),
				     "cannot get batt_therm channel\n");

	ret = pm8150b_parse_therm_dt(batt);
	if (ret)
		return ret;

	ret = pm8150b_program_therm(batt);
	if (ret)
		dev_err(dev, "写入 FG 热敏配置失败：%d\n", ret);

	psy_cfg.drv_data = batt;
	psy_cfg.fwnode = dev_fwnode(dev);

	batt->battery_psy = devm_power_supply_register(dev, &pm8150b_battery_desc,
						       &psy_cfg);
	if (IS_ERR(batt->battery_psy))
		return dev_err_probe(dev, PTR_ERR(batt->battery_psy),
				     "failed to register battery power_supply\n");

	batt->usb_psy = devm_power_supply_register(dev, &pm8150b_usb_desc,
						   &psy_cfg);
	if (IS_ERR(batt->usb_psy))
		return dev_err_probe(dev, PTR_ERR(batt->usb_psy),
				     "failed to register USB power_supply\n");

	for (i = 0; i < ARRAY_SIZE(pm8150b_input_irqs); i++) {
		int irq;

		irq = platform_get_irq_byname(pdev, pm8150b_input_irqs[i]);
		if (irq < 0) {
			dev_warn(dev, "no %s irq: %d, falling back to polling\n",
				 pm8150b_input_irqs[i], irq);
			continue;
		}
		ret = devm_request_irq(dev, irq, pm8150b_input_isr, 0,
				       pm8150b_input_irqs[i], batt);
		if (ret)
			dev_warn(dev, "cannot request %s irq: %d\n",
				 pm8150b_input_irqs[i], ret);
	}

	ret = devm_delayed_work_autocancel(dev, &batt->wdog_work,
					   pm8150b_wdog_work);
	if (ret)
		return ret;

	pm8150b_pet_wdog(batt);
	pm8150b_ensure_charging(batt);
	schedule_delayed_work(&batt->wdog_work,
			      msecs_to_jiffies(WDOG_PET_INTERVAL_MS));

	dev_info(dev, "PM8150B battery and charger registered\n");
	return 0;
}

static const struct of_device_id pm8150b_battery_of_match[] = {
	{ .compatible = "qcom,pm8150b-battery" },
	{ }
};
MODULE_DEVICE_TABLE(of, pm8150b_battery_of_match);

static struct platform_driver pm8150b_battery_driver = {
	.probe = pm8150b_battery_probe,
	.driver = {
		.name = "pm8150b-battery",
		.of_match_table = pm8150b_battery_of_match,
	},
};
module_platform_driver(pm8150b_battery_driver);

MODULE_DESCRIPTION("Qualcomm PM8150B battery and charger driver");
MODULE_LICENSE("GPL");
