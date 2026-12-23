// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#define SMB5_CHGR_FAST_CHARGE_CURRENT_CFG	0x1061
#define SMB5_CHGR_FLOAT_VOLTAGE_CFG		0x1070
#define SMB5_USBIN_INT_RT_STS			0x1310
#define SMB5_USBIN_PLUGIN_BIT			BIT(4)
#define SMB5_USBIN_CMD_IL			0x1340
#define SMB5_USBIN_SUSPEND_BIT			BIT(0)
#define SMB5_CMD_ICL_OVERRIDE			0x1342
#define SMB5_ICL_OVERRIDE_BIT			BIT(0)
#define SMB5_USBIN_ADAPTER_ALLOW_OVERRIDE	0x1344
#define SMB5_ALLOW_DEFAULT			0x00
#define SMB5_ALLOW_9V				BIT(1)
#define SMB5_ALLOW_CONTINUOUS			BIT(3)
#define SMB5_USBIN_ADAPTER_ALLOW_CFG		0x1360
#define SMB5_ADAPTER_ALLOW_5V_TO_9V		0x08
#define SMB5_USBIN_LOAD_CFG			0x1365
#define SMB5_ICL_OVERRIDE_AFTER_APSD_BIT	BIT(4)
#define SMB5_USBIN_ICL_OPTIONS			0x1366
#define SMB5_USBIN_MODE_CHG_BIT			BIT(0)
#define SMB5_USBIN_ICL_OPTIONS_DEFAULT		0x02
#define SMB5_USBIN_CURRENT_LIMIT_CFG		0x1370
#define SMB5_ICL_STEP_MA		50
#define SMB5_ICL_MIN_MA			500
#define SMB5_ICL_MAX_MA			3000
#define SMB5_ICL_DEFAULT_MA		1500
#define SMB5_FLOAT_VOLTAGE_MV		4400
#define SMB5_FCC_MA			5000
#define SMB5_FLOAT_MV_MIN		3600
#define SMB5_FLOAT_STEP_MV		10
#define SMB5_FCC_STEP_MA		50

#define RT8979_REG_ID				0x01
#define RT8979_REG_MUIC_CTRL1			0x02
#define RT8979_SW_OPEN_BIT			BIT(4)
#define RT8979_INT_MASK_BIT			BIT(0)
#define RT8979_REG_INT1				0x03
#define RT8979_REG_INT_MASK1			0x04
#define RT8979_REG_DEVICE_TYPE_1		0x08
#define RT8979_REG_TIMING_SET2			0x0d
#define RT8979_REG_MUIC_CTRL2			0x0e
#define RT8979_SCP_EN_BIT			BIT(6)
#define RT8979_DCD_TIMEOUT_EN_BIT		BIT(0)
#define RT8979_REG_MUIC_CTRL3			0x10
#define RT8979_REG_MUIC_STATUS1			0x12
#define RT8979_REG_MUIC_STATUS2			0x13
#define RT8979_REG_RESET			0x19
#define RT8979_REG_USBCHGEN			0xa4
#define RT8979_USBCHGEN_BIT			BIT(6)
#define RT8979_REG_ACCP_STATUS			0x40
#define RT8979_REG_ACCP_CNTL			0x41
#define RT8979_REG_ACCP_CMD			0x44
#define RT8979_REG_ACCP_ADDR			0x47
#define RT8979_REG_ACCP_DATA			0x48
#define RT8979_REG_ACCP_INT1			0x59
#define RT8979_REG_ACCP_INT2			0x5a
#define RT8979_REG_ACCP_INT_MASK1		0x5b
#define RT8979_REG_ACCP_INT_MASK2		0x5c
#define RT8979_REG_TEST_MODE			0xa0
#define RT8979_REG_EFUSE_PRETRIM		0xd0
#define RT8979_REG_EFUSE_CTRL			0xd1
#define RT8979_REG_EFUSE_PRETRIM_EN		0xd2
#define RT8979_REG_EFUSE_READ			0xd3
#define RT8979_TEST_MODE_VAL			0x38
#define RT8979_EFUSE_CTRL_VAL			0x0a
#define RT8979_EFUSE_PRETRIM_EN_VAL		0x20
#define RT8979_EFUSE_PRETRIM_EN_READ_VAL	0x40
#define RT8979_EFUSE_PRETRIM_XOR		0x08
#define RT8979_OSC_MIN				1
#define RT8979_OSC_MAX				15

#define RT8979_ACCP_STATUS_MASK			GENMASK(7, 6)
#define RT8979_ACCP_STATUS_GOOD			GENMASK(7, 6)
#define RT8979_ACCP_CHARGER_BIT			BIT(7)
#define RT8979_ACCP_CMD_RD			0x0c
#define RT8979_ACCP_CMD_WR			0x0b
#define RT8979_ACCP_CNTL_MASK			(BIT(0) | BIT(2) | BIT(3))
#define RT8979_ACCP_CNTL_GO			(BIT(3) | BIT(0))
#define RT8979_ACCP_INT1_CMDCPL			BIT(7)
#define RT8979_ACCP_INT1_ACK			BIT(6)
#define RT8979_ACCP_INT1_CRCPAR			BIT(3)
#define RT8979_ACCP_INT2_CRCRX			BIT(4)
#define RT8979_ACCP_INT2_PARRX			BIT(3)
#define RT8979_DEV_TYPE1_DCP			BIT(6)
#define RT8979_DEV_TYPE1_CDP			BIT(5)
#define RT8979_DEV_TYPE1_SDP			BIT(2)
#define RT8979_MUIC_STATUS1_DCDT		BIT(3)
#define RT8979_MUIC_STATUS1_UVLO		BIT(2)
#define RT8979_USB_STATUS_SHIFT			4
#define RT8979_USB_STATUS_MASK			GENMASK(6, 4)
#define RT8979_USB_STATUS_NOVBUS		0
#define RT8979_USB_STATUS_UNDER_GOING		1
#define RT8979_USB_STATUS_SDP			2
#define RT8979_USB_STATUS_SDP_NSTD		3
#define RT8979_USB_STATUS_DCP			4
#define RT8979_USB_STATUS_CDP			5
#define RT8979_REG_TM_MUIC1			0xa1
#define RT8979_TM_MUIC1_VAL			0x10
#define RT8979_REG_PASS_CODE			0xa0
#define RT8979_PASS_CODE_VAL			0x38
#define RT8979_DCD_TIMEOUT_SHIFT		4
#define RT8979_DCD_TIMEOUT_MASK			GENMASK(5, 4)
#define RT8979_DCD_TIMEOUT_600MS		1
#define RT8979_DCD_TIMEOUT_1200MS		3
#define RT8979_SDP_RETRY_MAX			2
#define RT8979_NSTD_RETRY_MAX			5
#define RT8979_INTB_WATCHDOG_1000MS		3
#define RT8979_INT_ATTACH			BIT(0)
#define RT8979_INT_DETACH			BIT(1)
#define RT8979_INT_VBUS_CHANGE			BIT(5)
#define RT8979_INT_DEVICE_CHANGE		BIT(4)
#define RT8979_INT_WAKE_BITS			(RT8979_INT_ATTACH | RT8979_INT_DETACH | \
						 RT8979_INT_VBUS_CHANGE | \
						 RT8979_INT_DEVICE_CHANGE)

#define RT9759_REG_BAT_OVP			0x00
#define RT9759_REG_BAT_OCP			0x02
#define RT9759_REG_AC_OVP			0x05
#define RT9759_REG_BUS_OVP			0x06
#define RT9759_REG_BUS_OCP_UCP			0x08
#define RT9759_REG_CONVERTER_STATE		0x0a
#define RT9759_REG_CONTROL			0x0b
#define RT9759_REG_CHRG_CTL			0x0c
#define RT9759_REG_INT_MASK			0x0f
#define RT9759_REG_FLT_FLAG			0x11
#define RT9759_REG_FLT_MASK			0x12
#define RT9759_REG_PART_INFO			0x13
#define RT9759_REG_ADC_CTRL			0x14
#define RT9759_REG_ADC_FN_DIS			0x15
#define RT9759_REG_IBUS_ADC			0x16
#define RT9759_REG_VBUS_ADC			0x18
#define RT9759_REG_VOUT_ADC			0x1c
#define RT9759_REG_VBAT_ADC			0x1e
#define RT9759_REG_IBAT_ADC			0x20
#define RT9759_REG_TDIE_ADC			0x26
#define RT9759_REG_CTRL				0x2b
#define RT9759_REG_STAT_FLAG			0x2e

#define RT9759_DEVICE_ID_MASK			GENMASK(3, 0)
#define RT9759_DEVICE_ID			8
#define RT9759_CHARGE_EN_BIT			BIT(7)
#define RT9759_CHARGE_CTL_INIT			0x0e
#define RT9759_CONTROL_INIT			0x46
#define RT9759_ADC_CTRL_INIT			0xa0
#define RT9759_ADC_FN_DIS_INIT			0x02
#define RT9759_FLT_MASK_INIT			0x0f
#define RT9759_FLT_FLAG_CRITICAL		0xf0
#define RT9759_CONVERTER_CRITICAL		(BIT(7) | BIT(6) | BIT(1))
#define RT9759_WATCHDOG_DIS_BIT			BIT(2)
#define RT9759_RSEN_2MOHM			BIT(1)

#define SCP_REG_CTRL0				0xa0
#define SCP_OUTPUT_MODE_BIT			BIT(6)
#define SCP_REG_CTRL1				0xa1
#define SCP_REG_INSIDE_TEMP			0xa6
#define SCP_REG_PORT_TEMP			0xa7
#define SCP_REG_READ_VOUT_H			0xa8
#define SCP_REG_READ_VOUT_L			0xa9
#define SCP_REG_VSET_BOUND_H			0xb0
#define SCP_REG_VSET_BOUND_L			0xb1
#define SCP_REG_ISET_BOUND_H			0xb2
#define SCP_REG_ISET_BOUND_L			0xb3
#define SCP_REG_VSET_H				0xb8
#define SCP_REG_VSET_L				0xb9
#define SCP_REG_VENDOR_H			0x82
#define SCP_REG_VENDOR_L			0x83
#define SCP_RESET_BIT				BIT(5)
#define SCP_VENDOR_IWATT			0x80a2
#define SCP_REG_READ_IOUT			0xc9
#define SCP_REG_VSSET				0xca
#define SCP_REG_ISSET				0xcb
#define SCP_REG_MAX_IEER			0x99
#define SCP_REG_ADP_TYPE0			0x7e
#define SCP_REG_ADP_TYPE1			0x80
#define SCP_ADP_TYPE0_SC_BIT			BIT(3)
#define SCP_ADP_TYPE0_A_B_MASK			(BIT(7) | BIT(5) | BIT(4))

#define FCP_REG_VOUT_CONFIG			0x2c
#define FCP_REG_OUTPUT_CTL			0x2b
#define FCP_REG_CAPABILITIES			0x21
#define FCP_REG_MAX_POWER			0x22
#define FCP_REG_STATUS				0x28
#define FCP_REG_VOUT_STEP_MV			100
#define FCP_MAX_POWER_STEP_MW			500
#define FCP_STATUS_FAULT_MASK			GENMASK(3, 0)

#define DC_MAX_ADAPTER_MV		11000
#define DC_INIT_ADAPTER_VSET_MV		8800
#define DC_MAX_ADAPTER_MA		2500
#define DC_INIT_DELTA_MV		450
#define DC_INIT_ISET_MA			2000
#define DC_VSTEP_MV			20
#define DC_MIN_OPEN_IBUS_MA		800
#define DC_BAT_MIN_MV			3550
#define DC_BAT_MAX_MV			4380
#define DC_BAT_TEMP_MIN_DECIC		100
#define DC_BAT_TEMP_MAX_DECIC		450
#define DC_MAX_TEMP_C			115
#define DC_ADAPTER_LEAK_MA		300
#define DC_ADAPTER_ABS_MAX_MV		11200
#define DC_DELTA_ERR_MA			300
#define DC_DELTA_ERR_HIGH_MA		150
#define DC_SETTLE_MS			1200
#define DC_BC12_TIMEOUT_MS		3500
#define DC_WORK_ACTIVE_MS		500
#define DC_WORK_IDLE_MS			1000
#define DC_SCP_WORK_MS			20
#define DC_SCP_WTD_KICK_MS		1000
#define DC_FIRST_CC_STAGE_MS		600000
#define DC_LOG_INTERVAL_MS		10000
#define DC_RAMP_STEP_DELAY_US		5000
#define DC_RAMP_MAX_STEPS		30
#define DC_SCP_WATCHDOG_S		3
#define DC_FULL_PATH_RES_MAX_MOHM	500
#define DC_PATH_RES_LOW_MOHM		300
#define DC_PATH_RES_LOW_CUR_MA		6000
#define DC_PATH_RES_MID_CUR_MA		4000
#define DC_PATH_RES_SAMPLE_COUNT	3
#define DC_CABLE_MAX_CURRENT_MA		6000

enum pm8150b_fast_charge_bc12_type {
	PM8150B_FAST_CHARGE_BC12_UNKNOWN = 0,
	PM8150B_FAST_CHARGE_BC12_PENDING,
	PM8150B_FAST_CHARGE_BC12_SDP,
	PM8150B_FAST_CHARGE_BC12_CDP,
	PM8150B_FAST_CHARGE_BC12_DCP,
};

enum pm8150b_fast_charge_probe_state {
	PM8150B_FAST_CHARGE_PROBE_DONE = 0,
	PM8150B_FAST_CHARGE_PROBE_BC12,
	PM8150B_FAST_CHARGE_PROBE_ACCP,
};

struct pm8150b_fast_charge_batt {
	int capacity;
	int voltage_mv;
	int current_ma;
	int temp_decic;
};

struct pm8150b_fast_charge_pd {
	bool online;
	int usb_type;
	int voltage_mv;
	int current_ma;
};

struct pm8150b_fast_charge_rt9759_info {
	bool enabled;
	u8 fault_flag;
	u8 converter_state;
	int ibus_ma;
	int vbus_mv;
	int vout_mv;
	int vbat_mv;
	int ibat_ma;
	int tdie_c;
};

struct pm8150b_fast_charge {
	struct device *dev;
	struct regmap *regmap;
	struct i2c_adapter *adapter;
	struct power_supply *battery_psy;
	struct power_supply *usb_psy;
	struct power_supply *tcpm_psy;
	struct power_supply *psy;
	struct power_supply_desc psy_desc;
	struct notifier_block psy_nb;
	struct regulator *dpdm_reg;
	bool dpdm_enabled;
	struct delayed_work work;
	struct mutex lock;
	spinlock_t irq_lock;
	bool stopping;
	int irq;
	u16 rt8979_addr;
	u16 rt9759_addr;

	bool hiz_known;
	bool hiz;
	bool buck_valid;
	bool buck_blocked;
	int buck_mv;
	int buck_ma;
	unsigned int buck_allow;
	int charge_fcc_ma;
	int charge_fv_mv;

	bool rt8979_trim_known;
	int rt8979_trim_code;
	int rt8979_trim_adjust;
	bool adapter_online;
	unsigned long attach_jiffies;
	enum pm8150b_fast_charge_probe_state probe_state;
	enum pm8150b_fast_charge_bc12_type bc12_type;
	int bc12_sdp_retries;
	int bc12_nstd_retries;
	bool rt8979_init_ok;
	int attach_retries;
	unsigned int accp_polls;
	bool accp_restarted;
	bool accp_checked;

	bool fcp_active;
	int fcp_max_ma;

	bool scp_attempted;
	bool scp_active;
	bool scp_done;
	int scp_iatemp;
	int scp_ierr;
	int scp_stage;
	int scp_vset;
	int scp_iset;
	int scp_resist_max_ma;
	int scp_cable_max_ma;
	unsigned long scp_start_jiffies;
	unsigned long scp_regulate_jiffies;
	unsigned long scp_wtd_jiffies;
	unsigned long last_log_jiffies;
};

static void pm8150b_fast_charge_kick(struct pm8150b_fast_charge *chg, unsigned int delay_ms)
{
	unsigned long delay = msecs_to_jiffies(delay_ms);

	if (READ_ONCE(chg->stopping))
		return;
	mod_delayed_work(system_wq, &chg->work, delay);
}

static int pm8150b_fast_charge_i2c_write(struct pm8150b_fast_charge *chg, u16 addr, u8 reg,
			 const u8 *data, int len)
{
	u8 buf[8];
	struct i2c_msg msg;
	int ret;

	if (len < 0 || len > (int)sizeof(buf) - 1)
		return -EINVAL;
	buf[0] = reg;
	if (len)
		memcpy(&buf[1], data, len);
	msg.addr = addr;
	msg.flags = 0;
	msg.len = len + 1;
	msg.buf = buf;
	ret = i2c_transfer(chg->adapter, &msg, 1);
	return ret == 1 ? 0 : (ret < 0 ? ret : -EIO);
}

static int pm8150b_fast_charge_i2c_read(struct pm8150b_fast_charge *chg, u16 addr, u8 reg,
			u8 *data, int len)
{
	u8 regbuf = reg;
	struct i2c_msg msgs[2];
	int ret;

	msgs[0].addr = addr;
	msgs[0].flags = 0;
	msgs[0].len = 1;
	msgs[0].buf = &regbuf;
	msgs[1].addr = addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = len;
	msgs[1].buf = data;
	ret = i2c_transfer(chg->adapter, msgs, 2);
	return ret == 2 ? 0 : (ret < 0 ? ret : -EIO);
}

static int pm8150b_fast_charge_read_u8(struct pm8150b_fast_charge *chg, u16 addr, u8 reg, u8 *val)
{
	return pm8150b_fast_charge_i2c_read(chg, addr, reg, val, 1);
}

static int pm8150b_fast_charge_write_u8(struct pm8150b_fast_charge *chg, u16 addr, u8 reg, u8 val)
{
	return pm8150b_fast_charge_i2c_write(chg, addr, reg, &val, 1);
}

static int pm8150b_fast_charge_update_u8(struct pm8150b_fast_charge *chg, u16 addr, u8 reg,
			 u8 mask, u8 val)
{
	u8 old;
	int ret;

	ret = pm8150b_fast_charge_read_u8(chg, addr, reg, &old);
	if (ret)
		return ret;
	old = (old & ~mask) | (val & mask);
	return pm8150b_fast_charge_write_u8(chg, addr, reg, old);
}

static int pm8150b_fast_charge_read_word(struct pm8150b_fast_charge *chg, u16 addr, u8 reg, s16 *val)
{
	u8 buf[2];
	u16 raw;
	int ret;

	ret = pm8150b_fast_charge_i2c_read(chg, addr, reg, buf, 2);
	if (ret)
		return ret;
	raw = ((u16)buf[0] << 8) | buf[1];
	*val = (s16)raw;
	return 0;
}

static int pm8150b_fast_charge_smb_set_hiz(struct pm8150b_fast_charge *chg, bool hiz)
{
	int ret;

	if (chg->hiz_known && chg->hiz == hiz)
		return 0;
	ret = regmap_update_bits(chg->regmap, SMB5_USBIN_CMD_IL,
				 SMB5_USBIN_SUSPEND_BIT,
				 hiz ? SMB5_USBIN_SUSPEND_BIT : 0);
	if (ret) {
		chg->hiz_known = false;
		return ret;
	}
	chg->hiz = hiz;
	chg->hiz_known = true;
	if (hiz)
		chg->buck_valid = false;
	return 0;
}

static int pm8150b_fast_charge_smb_write_buck(struct pm8150b_fast_charge *chg, unsigned int allow, int ma)
{
	u8 raw;
	int ret;

	if (ma < SMB5_ICL_MIN_MA)
		ma = SMB5_ICL_MIN_MA;
	if (ma > SMB5_ICL_MAX_MA)
		ma = SMB5_ICL_MAX_MA;
	raw = ma / SMB5_ICL_STEP_MA;
	if (raw < SMB5_ICL_MIN_MA / SMB5_ICL_STEP_MA)
		raw = SMB5_ICL_MIN_MA / SMB5_ICL_STEP_MA;
	if (raw > SMB5_ICL_MAX_MA / SMB5_ICL_STEP_MA)
		raw = SMB5_ICL_MAX_MA / SMB5_ICL_STEP_MA;

	if (allow == SMB5_ALLOW_DEFAULT) {
		ret = regmap_write(chg->regmap,
				   SMB5_USBIN_ADAPTER_ALLOW_OVERRIDE, allow);
		if (ret)
			return ret;
		ret = regmap_write(chg->regmap,
				   SMB5_USBIN_CURRENT_LIMIT_CFG, raw);
		if (ret)
			return ret;
		ret = regmap_update_bits(chg->regmap, SMB5_USBIN_ICL_OPTIONS,
					 SMB5_USBIN_MODE_CHG_BIT,
					 SMB5_USBIN_MODE_CHG_BIT);
		if (ret)
			return ret;
		ret = regmap_update_bits(chg->regmap, SMB5_CMD_ICL_OVERRIDE,
					 SMB5_ICL_OVERRIDE_BIT,
					 SMB5_ICL_OVERRIDE_BIT);
		if (ret)
			return ret;
		ret = regmap_update_bits(chg->regmap, SMB5_USBIN_LOAD_CFG,
					 SMB5_ICL_OVERRIDE_AFTER_APSD_BIT, 0);
		if (ret)
			return ret;
	} else {
		ret = regmap_write(chg->regmap,
				   SMB5_USBIN_CURRENT_LIMIT_CFG, raw);
		if (ret)
			return ret;
		ret = regmap_update_bits(chg->regmap, SMB5_USBIN_ICL_OPTIONS,
					 SMB5_USBIN_MODE_CHG_BIT,
					 SMB5_USBIN_MODE_CHG_BIT);
		if (ret)
			return ret;
		ret = regmap_update_bits(chg->regmap, SMB5_CMD_ICL_OVERRIDE,
					 SMB5_ICL_OVERRIDE_BIT,
					 SMB5_ICL_OVERRIDE_BIT);
		if (ret)
			return ret;
		ret = regmap_update_bits(chg->regmap, SMB5_USBIN_LOAD_CFG,
					 SMB5_ICL_OVERRIDE_AFTER_APSD_BIT, 0);
		if (ret)
			return ret;
		ret = regmap_write(chg->regmap,
				   SMB5_USBIN_ADAPTER_ALLOW_OVERRIDE, allow);
		if (ret)
			return ret;
	}
	return 0;
}

static int pm8150b_fast_charge_smb_set_profile(struct pm8150b_fast_charge *chg, int fcc_ma, int fv_mv)
{
	unsigned int fcc_raw, fv_raw;
	int ret;

	if (chg->charge_fcc_ma == fcc_ma && chg->charge_fv_mv == fv_mv)
		return 0;
	fcc_raw = fcc_ma / SMB5_FCC_STEP_MA;
	fv_raw = (fv_mv - SMB5_FLOAT_MV_MIN) / SMB5_FLOAT_STEP_MV;
	ret = regmap_write(chg->regmap, SMB5_CHGR_FLOAT_VOLTAGE_CFG,
			   fv_raw);
	if (ret)
		return ret;
	ret = regmap_write(chg->regmap, SMB5_CHGR_FAST_CHARGE_CURRENT_CFG,
			   fcc_raw);
	if (ret)
		return ret;
	chg->charge_fcc_ma = fcc_ma;
	chg->charge_fv_mv = fv_mv;
	return 0;
}

static int pm8150b_fast_charge_apply_buck(struct pm8150b_fast_charge *chg, int mv, int ma,
			  unsigned int allow)
{
	int ret;

	if (chg->buck_valid && !chg->hiz && chg->buck_mv == mv &&
	    chg->buck_ma == ma && chg->buck_allow == allow)
		return 0;
	ret = pm8150b_fast_charge_smb_write_buck(chg, allow, ma);
	if (ret) {
		chg->buck_valid = false;
		return ret;
	}
	ret = pm8150b_fast_charge_smb_set_hiz(chg, false);
	if (ret) {
		chg->buck_valid = false;
		return ret;
	}
	chg->buck_valid = true;
	chg->buck_mv = mv;
	chg->buck_ma = (ma / SMB5_ICL_STEP_MA) * SMB5_ICL_STEP_MA;
	chg->buck_allow = allow;
	return 0;
}

static int pm8150b_fast_charge_read_battery(struct pm8150b_fast_charge *chg, struct pm8150b_fast_charge_batt *batt)
{
	union power_supply_propval val;
	int ret;

	if (!chg->battery_psy)
		return -ENODEV;
	ret = power_supply_get_property(chg->battery_psy,
					POWER_SUPPLY_PROP_CAPACITY, &val);
	if (ret)
		return ret;
	batt->capacity = clamp(val.intval, 0, 100);
	ret = power_supply_get_property(chg->battery_psy,
					POWER_SUPPLY_PROP_VOLTAGE_NOW, &val);
	if (ret)
		return ret;
	batt->voltage_mv = val.intval / 1000;
	ret = power_supply_get_property(chg->battery_psy,
					POWER_SUPPLY_PROP_CURRENT_NOW, &val);
	if (ret)
		return ret;
	batt->current_ma = val.intval / 1000;
	ret = power_supply_get_property(chg->battery_psy,
					POWER_SUPPLY_PROP_TEMP, &val);
	if (ret)
		return ret;
	batt->temp_decic = val.intval;
	return 0;
}

static int pm8150b_fast_charge_read_vbus_present(struct pm8150b_fast_charge *chg, bool *present)
{
	unsigned int val;
	int ret;

	ret = regmap_read(chg->regmap, SMB5_USBIN_INT_RT_STS, &val);
	if (ret)
		return ret;
	*present = !!(val & SMB5_USBIN_PLUGIN_BIT);
	return 0;
}

static int pm8150b_fast_charge_get_tcpm_psy(struct pm8150b_fast_charge *chg)
{
	struct power_supply *psy;

	if (chg->tcpm_psy)
		return 0;
	psy = devm_power_supply_get_by_reference(chg->dev, "power-supplies");
	if (IS_ERR_OR_NULL(psy))
		return IS_ERR(psy) ? PTR_ERR(psy) : -EPROBE_DEFER;
	chg->tcpm_psy = psy;
	return 0;
}

static bool pm8150b_fast_charge_pd_contract_active(const struct pm8150b_fast_charge_pd *pd)
{
	switch (pd->usb_type) {
	case POWER_SUPPLY_USB_TYPE_PD:
	case POWER_SUPPLY_USB_TYPE_PD_DRP:
	case POWER_SUPPLY_USB_TYPE_PD_PPS:
	case POWER_SUPPLY_USB_TYPE_PD_SPR_AVS:
	case POWER_SUPPLY_USB_TYPE_PD_PPS_SPR_AVS:
		return true;
	default:
		return false;
	}
}

static bool pm8150b_fast_charge_pd_ready(const struct pm8150b_fast_charge_pd *pd)
{
	return pd->online && pm8150b_fast_charge_pd_contract_active(pd);
}

static int pm8150b_fast_charge_bc12_limit_ma(const struct pm8150b_fast_charge *chg)
{
	switch (chg->bc12_type) {
	case PM8150B_FAST_CHARGE_BC12_SDP:
		return 500;
	case PM8150B_FAST_CHARGE_BC12_CDP:
	case PM8150B_FAST_CHARGE_BC12_DCP:
		return 1500;
	default:
		return 500;
	}
}

static bool pm8150b_fast_charge_jeita_profile(const struct pm8150b_fast_charge_batt *batt, int *fcc_ma,
			      int *fv_mv)
{
	int temp = batt->temp_decic;

	if (temp < 0 || temp >= 600)
		return false;
	if (temp < 50) {
		*fcc_ma = 715;
		*fv_mv = 4400;
	} else if (temp < 100) {
		*fcc_ma = 2145;
		*fv_mv = 4400;
	} else if (temp < 450) {
		*fcc_ma = 5000;
		*fv_mv = 4400;
	} else {
		*fcc_ma = 2500;
		*fv_mv = 4100;
	}
	return true;
}

static void pm8150b_fast_charge_read_pd(struct pm8150b_fast_charge *chg, struct pm8150b_fast_charge_pd *pd)
{
	union power_supply_propval val;
	int ret;

	memset(pd, 0, sizeof(*pd));
	if (pm8150b_fast_charge_get_tcpm_psy(chg))
		return;
	ret = power_supply_get_property(chg->tcpm_psy,
					POWER_SUPPLY_PROP_ONLINE, &val);
	if (ret)
		return;
	pd->online = val.intval != 0;
	if (!pd->online)
		return;
	ret = power_supply_get_property(chg->tcpm_psy,
					POWER_SUPPLY_PROP_USB_TYPE, &val);
	if (!ret)
		pd->usb_type = val.intval;
	ret = power_supply_get_property(chg->tcpm_psy,
					POWER_SUPPLY_PROP_VOLTAGE_NOW, &val);
	if (!ret)
		pd->voltage_mv = val.intval / 1000;
	ret = power_supply_get_property(chg->tcpm_psy,
					POWER_SUPPLY_PROP_CURRENT_MAX, &val);
	if (!ret)
		pd->current_ma = val.intval / 1000;
}

static void pm8150b_fast_charge_notify_status(struct pm8150b_fast_charge *chg)
{
	if (chg->psy)
		power_supply_changed(chg->psy);
	if (chg->battery_psy)
		power_supply_changed(chg->battery_psy);
	if (chg->usb_psy)
		power_supply_changed(chg->usb_psy);
}

static int pm8150b_fast_charge_psy_get_property(struct power_supply *psy,
				enum power_supply_property psp,
				union power_supply_propval *val)
{
	struct pm8150b_fast_charge *chg = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		val->intval = READ_ONCE(chg->scp_active) ?
			POWER_SUPPLY_CHARGE_TYPE_FAST :
			POWER_SUPPLY_CHARGE_TYPE_NONE;
		return 0;
	default:
		return -EINVAL;
	}
}

/* ---------- RT8979 / ACCP ---------- */

static int pm8150b_fast_charge_rt8979_osc_adjust(struct pm8150b_fast_charge *chg, int delta)
{
	int new_adjust, total;
	u8 val;
	int ret;

	if (!chg->rt8979_trim_known)
		return -EINVAL;
	new_adjust = chg->rt8979_trim_adjust + delta;
	total = chg->rt8979_trim_code + new_adjust;
	if (total < RT8979_OSC_MIN || total > RT8979_OSC_MAX) {
		dev_err_ratelimited(chg->dev, "RT8979 osc 超出范围：%d\n", total);
		return -ERANGE;
	}
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_TEST_MODE,
			   RT8979_TEST_MODE_VAL);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_EFUSE_CTRL,
			   RT8979_EFUSE_CTRL_VAL);
	if (ret)
		goto out_test;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr,
			   RT8979_REG_EFUSE_PRETRIM,
			   (u8)((total ^ RT8979_EFUSE_PRETRIM_XOR)));
	if (ret)
		goto out_test;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr,
			   RT8979_REG_EFUSE_PRETRIM_EN,
			   RT8979_EFUSE_PRETRIM_EN_VAL);
	if (ret)
		goto out_test;
	usleep_range(50000, 51000);
	ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr, RT8979_REG_EFUSE_READ, &val);
	if (ret)
		goto out_test;
	chg->rt8979_trim_adjust = new_adjust;
out_test:
	{
		int ret2 = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr,
				      RT8979_REG_TEST_MODE, 0x00);

		if (!ret)
			ret = ret2;
	}
	return ret;
}

static int pm8150b_fast_charge_rt8979_trim_init(struct pm8150b_fast_charge *chg)
{
	u8 val;
	int ret, ret2;

	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_TEST_MODE,
			   RT8979_TEST_MODE_VAL);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_EFUSE_CTRL,
			   RT8979_EFUSE_CTRL_VAL);
	if (ret)
		goto out_test;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr,
			   RT8979_REG_EFUSE_PRETRIM_EN,
			   RT8979_EFUSE_PRETRIM_EN_READ_VAL);
	if (ret)
		goto out_test;
	usleep_range(30000, 31000);
	ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr, RT8979_REG_EFUSE_READ, &val);
	if (ret)
		goto out_test;
	chg->rt8979_trim_code = clamp(val, RT8979_OSC_MIN, RT8979_OSC_MAX);
	chg->rt8979_trim_adjust = 0;
	chg->rt8979_trim_known = true;
out_test:
	ret2 = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_TEST_MODE,
			    0x00);
	if (!ret)
		ret = ret2;
	if (ret)
		return ret;
	return pm8150b_fast_charge_rt8979_osc_adjust(chg, 0);
}

static int pm8150b_fast_charge_rt8979_prepare_attach(struct pm8150b_fast_charge *chg)
{
	u8 id = 0, tmp;
	int ret;

	ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr, RT8979_REG_ID, &id);
	if (ret)
		return ret;
	if ((id & 0x07) != 0x01) {
		dev_err(chg->dev, "0x25 不是 RT8979：ID=0x%02x\n", id);
		return -ENODEV;
	}
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_RESET, 0x01);
	if (ret)
		return ret;
	usleep_range(1000, 1100);
	if (!chg->rt8979_trim_known) {
		ret = pm8150b_fast_charge_rt8979_trim_init(chg);
		if (ret)
			return ret;
	}
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_ACCP_CMD, 0x01);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_MUIC_CTRL2,
			    RT8979_SCP_EN_BIT | RT8979_DCD_TIMEOUT_EN_BIT,
			    RT8979_SCP_EN_BIT | RT8979_DCD_TIMEOUT_EN_BIT);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_ACCP_CMD,
			   RT8979_ACCP_CMD_WR);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_ACCP_ADDR, 0x00);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_TIMING_SET2,
			    0xf0, 0xd0);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_MUIC_CTRL3,
			    GENMASK(5, 4), BIT(5) | BIT(4));
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_USBCHGEN,
			    RT8979_USBCHGEN_BIT, RT8979_USBCHGEN_BIT);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_MUIC_CTRL1,
			    RT8979_SW_OPEN_BIT | RT8979_INT_MASK_BIT,
			    RT8979_SW_OPEN_BIT);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_INT_MASK1, 0xcc);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr,
			   RT8979_REG_ACCP_INT_MASK1, 0xff);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr,
			   RT8979_REG_ACCP_INT_MASK2, 0xff);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr, RT8979_REG_INT1, &tmp);
	return ret;
}

static int pm8150b_fast_charge_rt8979_restart_accp(struct pm8150b_fast_charge *chg)
{
	int ret;

	ret = pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_MUIC_CTRL1,
			    RT8979_SW_OPEN_BIT, 0);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_MUIC_CTRL2,
			    RT8979_SCP_EN_BIT, RT8979_SCP_EN_BIT);
	if (ret)
		return ret;
	usleep_range(30000, 31000);
	ret = pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_USBCHGEN,
			    RT8979_USBCHGEN_BIT, 0);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_MUIC_CTRL2,
			    RT8979_DCD_TIMEOUT_EN_BIT, 0);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_USBCHGEN,
			    RT8979_USBCHGEN_BIT, RT8979_USBCHGEN_BIT);
	if (ret)
		return ret;
	msleep(300);
	ret = pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_MUIC_CTRL1,
			    RT8979_SW_OPEN_BIT, RT8979_SW_OPEN_BIT);
	if (ret)
		return ret;
	return pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_MUIC_CTRL2,
			     RT8979_DCD_TIMEOUT_EN_BIT,
			     RT8979_DCD_TIMEOUT_EN_BIT);
}

static int pm8150b_fast_charge_rt8979_prepare_accp_comm(struct pm8150b_fast_charge *chg)
{
	int ret;

	ret = pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_MUIC_CTRL1,
			    RT8979_SW_OPEN_BIT, 0);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_ACCP_CMD,
			   RT8979_ACCP_CMD_WR);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_ACCP_ADDR, 0x00);
	if (ret)
		return ret;
	chg->rt8979_trim_adjust = 0;
	return pm8150b_fast_charge_rt8979_osc_adjust(chg, 0);
}

static int pm8150b_fast_charge_rt8979_set_dcd_timeout(struct pm8150b_fast_charge *chg, u8 code)
{
	return pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_TIMING_SET2,
			      RT8979_DCD_TIMEOUT_MASK,
			      code << RT8979_DCD_TIMEOUT_SHIFT);
}

static int pm8150b_fast_charge_rt8979_toggle_bc12(struct pm8150b_fast_charge *chg)
{
	u8 opt = 0;
	int ret, ret2;

	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_PASS_CODE,
			   RT8979_PASS_CODE_VAL);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_TM_MUIC1,
			   RT8979_TM_MUIC1_VAL);
	if (ret)
		goto out_tm;
	ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr, RT8979_REG_USBCHGEN, &opt);
	if (ret)
		goto out_tm;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_USBCHGEN,
			   opt & ~RT8979_USBCHGEN_BIT);
	if (ret)
		goto out_tm;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_USBCHGEN,
			   opt | RT8979_USBCHGEN_BIT);
	if (ret)
		goto out_tm;
	usleep_range(35000, 36000);
out_tm:
	ret2 = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_TM_MUIC1, 0x00);
	if (!ret)
		ret = ret2;
	ret2 = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_PASS_CODE, 0x00);
	if (!ret)
		ret = ret2;
	return ret;
}

static int pm8150b_fast_charge_rt8979_release_bc12(struct pm8150b_fast_charge *chg)
{
	return pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr, RT8979_REG_USBCHGEN,
			      RT8979_USBCHGEN_BIT, 0);
}

static void pm8150b_fast_charge_skip_accp_for_pd(struct pm8150b_fast_charge *chg, const char *reason)
{
	int ret;

	dev_info(chg->dev, "%s，跳过 ACCP 探测\n", reason);
	ret = pm8150b_fast_charge_rt8979_release_bc12(chg);
	if (ret)
		dev_warn(chg->dev, "RT8979 释放 BC1.2 通路失败：%d\n", ret);
	chg->probe_state = PM8150B_FAST_CHARGE_PROBE_DONE;
	chg->accp_checked = true;
}

static enum pm8150b_fast_charge_bc12_type pm8150b_fast_charge_rt8979_detect_bc12(struct pm8150b_fast_charge *chg)
{
	u8 status1 = 0, status2 = 0;
	int usb_status, ret;

	ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr, RT8979_REG_MUIC_STATUS1,
			  &status1);
	if (ret)
		return PM8150B_FAST_CHARGE_BC12_PENDING;
	ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr, RT8979_REG_MUIC_STATUS2,
			  &status2);
	if (ret)
		return PM8150B_FAST_CHARGE_BC12_PENDING;
	if (status1 & RT8979_MUIC_STATUS1_UVLO)
		return PM8150B_FAST_CHARGE_BC12_PENDING;
	usb_status = (status2 & RT8979_USB_STATUS_MASK) >>
		     RT8979_USB_STATUS_SHIFT;
	if (usb_status == RT8979_USB_STATUS_UNDER_GOING ||
	    usb_status == RT8979_USB_STATUS_NOVBUS)
		return PM8150B_FAST_CHARGE_BC12_PENDING;
	if (status1 & RT8979_MUIC_STATUS1_DCDT) {
		if (chg->bc12_nstd_retries < RT8979_NSTD_RETRY_MAX) {
			chg->bc12_nstd_retries++;
			pm8150b_fast_charge_rt8979_set_dcd_timeout(chg,
						   RT8979_DCD_TIMEOUT_1200MS);
			pm8150b_fast_charge_rt8979_toggle_bc12(chg);
			return PM8150B_FAST_CHARGE_BC12_PENDING;
		}
		chg->bc12_nstd_retries = 0;
		chg->bc12_sdp_retries = 0;
		pm8150b_fast_charge_rt8979_set_dcd_timeout(chg, RT8979_DCD_TIMEOUT_600MS);
		return PM8150B_FAST_CHARGE_BC12_UNKNOWN;
	}
	switch (usb_status) {
	case RT8979_USB_STATUS_SDP:
		if (chg->bc12_sdp_retries < RT8979_SDP_RETRY_MAX) {
			chg->bc12_sdp_retries++;
			pm8150b_fast_charge_rt8979_toggle_bc12(chg);
			return PM8150B_FAST_CHARGE_BC12_PENDING;
		}
		chg->bc12_sdp_retries = 0;
		chg->bc12_nstd_retries = 0;
		pm8150b_fast_charge_rt8979_set_dcd_timeout(chg, RT8979_DCD_TIMEOUT_600MS);
		return PM8150B_FAST_CHARGE_BC12_SDP;
	case RT8979_USB_STATUS_CDP:
		chg->bc12_sdp_retries = 0;
		chg->bc12_nstd_retries = 0;
		pm8150b_fast_charge_rt8979_set_dcd_timeout(chg, RT8979_DCD_TIMEOUT_600MS);
		return PM8150B_FAST_CHARGE_BC12_CDP;
	case RT8979_USB_STATUS_DCP:
		chg->bc12_sdp_retries = 0;
		chg->bc12_nstd_retries = 0;
		pm8150b_fast_charge_rt8979_set_dcd_timeout(chg, RT8979_DCD_TIMEOUT_600MS);
		return PM8150B_FAST_CHARGE_BC12_DCP;
	default:
		if (chg->bc12_nstd_retries < RT8979_NSTD_RETRY_MAX) {
			chg->bc12_nstd_retries++;
			pm8150b_fast_charge_rt8979_set_dcd_timeout(chg, RT8979_DCD_TIMEOUT_1200MS);
			pm8150b_fast_charge_rt8979_toggle_bc12(chg);
			return PM8150B_FAST_CHARGE_BC12_PENDING;
		}
		chg->bc12_nstd_retries = 0;
		chg->bc12_sdp_retries = 0;
		pm8150b_fast_charge_rt8979_set_dcd_timeout(chg, RT8979_DCD_TIMEOUT_600MS);
		return PM8150B_FAST_CHARGE_BC12_UNKNOWN;
	}
}

static int pm8150b_fast_charge_rt8979_wait_cmd(struct pm8150b_fast_charge *chg, bool *adjusted)
{
	u8 status = 0, int1 = 0, int2 = 0;
	int i, ret;

	*adjusted = false;
	ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr, RT8979_REG_ACCP_STATUS,
			  &status);
	if (ret)
		return ret;
	if (status == 0)
		return -EIO;
	for (i = 0; i < 5; i++) {
		usleep_range(30000, 31000);
		ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr,
				  RT8979_REG_ACCP_INT1, &int1);
		if (ret)
			return ret;
		ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr,
				  RT8979_REG_ACCP_INT2, &int2);
		if (ret)
			return ret;
		if (int1 || int2)
			break;
	}
	if (i == 5)
		return -ETIMEDOUT;
	if (int2 == 0) {
		if (int1 == RT8979_ACCP_INT1_CMDCPL) {
			ret = pm8150b_fast_charge_rt8979_osc_adjust(chg, -1);
			if (!ret) {
				*adjusted = true;
				return -EAGAIN;
			}
			return ret;
		}
		if (int1 == (RT8979_ACCP_INT1_CMDCPL |
			     RT8979_ACCP_INT1_CRCPAR)) {
			ret = pm8150b_fast_charge_rt8979_osc_adjust(chg, 1);
			if (!ret) {
				*adjusted = true;
				return -EAGAIN;
			}
			return ret;
		}
		if (int1 == (RT8979_ACCP_INT1_CMDCPL | RT8979_ACCP_INT1_ACK |
			     RT8979_ACCP_INT1_CRCPAR)) {
			pm8150b_fast_charge_rt8979_osc_adjust(chg, 1);
			return -EIO;
		}
	}
	if ((int1 & (RT8979_ACCP_INT1_CMDCPL | RT8979_ACCP_INT1_ACK)) ==
	    (RT8979_ACCP_INT1_CMDCPL | RT8979_ACCP_INT1_ACK) &&
	    !(int1 & RT8979_ACCP_INT1_CRCPAR) &&
	    !(int2 & (RT8979_ACCP_INT2_CRCRX | RT8979_ACCP_INT2_PARRX)))
		return 0;
	return -EIO;
}

static int pm8150b_fast_charge_rt8979_accp_xfer(struct pm8150b_fast_charge *chg, bool write,
				u8 reg, u8 *val)
{
	int attempts, adjusts, ret;
	bool adjusted;
	u8 dummy1, dummy2, ctl;

	for (attempts = 0, adjusts = 0; attempts < 4 && adjusts < 20;) {
		ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr,
				  RT8979_REG_ACCP_INT1, &dummy1);
		if (ret)
			return ret;
		ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr,
				  RT8979_REG_ACCP_INT2, &dummy2);
		if (ret)
			return ret;
		ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_ACCP_CMD,
				   write ? RT8979_ACCP_CMD_WR : RT8979_ACCP_CMD_RD);
		if (ret)
			return ret;
		ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_ACCP_ADDR,
				   reg);
		if (ret)
			return ret;
		if (write) {
			ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr,
					   RT8979_REG_ACCP_DATA, *val);
			if (ret)
				return ret;
		}
		ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr,
				  RT8979_REG_ACCP_CNTL, &ctl);
		if (ret)
			return ret;
		ctl &= ~RT8979_ACCP_CNTL_MASK;
		ctl |= RT8979_ACCP_CNTL_GO;
		ret = pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr,
				   RT8979_REG_ACCP_CNTL, ctl);
		if (ret)
			return ret;
		ret = pm8150b_fast_charge_rt8979_wait_cmd(chg, &adjusted);
		if (ret == -EAGAIN && adjusted) {
			adjusts++;
			continue;
		}
		if (ret) {
			attempts++;
			continue;
		}
		if (!write) {
			ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr,
					  RT8979_REG_ACCP_DATA, val);
			if (ret)
				return ret;
		}
		return 0;
	}
	return -EIO;
}

static int pm8150b_fast_charge_accp_read(struct pm8150b_fast_charge *chg, u8 reg, u8 *val)
{
	return pm8150b_fast_charge_rt8979_accp_xfer(chg, false, reg, val);
}

static int pm8150b_fast_charge_accp_write(struct pm8150b_fast_charge *chg, u8 reg, u8 val)
{
	return pm8150b_fast_charge_rt8979_accp_xfer(chg, true, reg, &val);
}

static int pm8150b_fast_charge_rt9759_check_id(struct pm8150b_fast_charge *chg)
{
	u8 id;
	int ret;

	ret = pm8150b_fast_charge_read_u8(chg, chg->rt9759_addr, RT9759_REG_PART_INFO, &id);
	if (ret)
		return ret;
	if ((id & RT9759_DEVICE_ID_MASK) != RT9759_DEVICE_ID) {
		dev_err(chg->dev, "0x65 不是 RT9759：ID=0x%02x\n", id);
		return -ENODEV;
	}
	return 0;
}

static int pm8150b_fast_charge_rt9759_update(struct pm8150b_fast_charge *chg, u8 reg, u8 mask,
			     u8 val)
{
	u8 old;
	int ret;

	ret = pm8150b_fast_charge_read_u8(chg, chg->rt9759_addr, reg, &old);
	if (ret)
		return ret;
	old = (old & ~mask) | (val & mask);
	return pm8150b_fast_charge_write_u8(chg, chg->rt9759_addr, reg, old);
}

static int pm8150b_fast_charge_rt9759_config(struct pm8150b_fast_charge *chg)
{
	u8 v;
	int ret;

	ret = pm8150b_fast_charge_rt9759_check_id(chg);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, RT9759_REG_CONTROL, BIT(7), BIT(7));
	if (ret)
		return ret;
	usleep_range(1000, 1200);
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt9759_addr, RT9759_REG_CONTROL,
			   RT9759_CONTROL_INIT);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt9759_addr, RT9759_REG_CHRG_CTL,
			   RT9759_CHARGE_CTL_INIT);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt9759_addr, RT9759_REG_INT_MASK, 0xff);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt9759_addr, RT9759_REG_FLT_MASK,
			   RT9759_FLT_MASK_INIT);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt9759_addr, RT9759_REG_ADC_CTRL,
			   RT9759_ADC_CTRL_INIT);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_write_u8(chg, chg->rt9759_addr, RT9759_REG_ADC_FN_DIS,
			   RT9759_ADC_FN_DIS_INIT);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, 0x01, BIT(7), 0);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, 0x03, BIT(7), 0);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, 0x04, BIT(7), 0);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, RT9759_REG_BUS_OVP, BIT(7), 0);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, 0x07, BIT(7), 0);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, 0x09, BIT(7), 0);
	if (ret)
		return ret;
	/* BAT OVP 5.0V, BAT OCP 10A, AC OVP 12V, BUS OVP 12V, IBUS OCP 4.75A */
	ret = pm8150b_fast_charge_rt9759_update(chg, RT9759_REG_BAT_OVP, 0x3f,
				(5000 - 3500) / 25);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, RT9759_REG_BAT_OCP, 0x7f,
				(10000 - 2000) / 100);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, RT9759_REG_AC_OVP, 0x07,
				(12000 - 11000) / 1000);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, RT9759_REG_BUS_OVP, 0x7f,
				(12000 - 6000) / 50);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, RT9759_REG_BUS_OCP_UCP, 0x0f,
				(4750 - 1000) / 250);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, RT9759_REG_CONTROL, GENMASK(6, 5), 3 << 5);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, RT9759_REG_CHRG_CTL, GENMASK(4, 3), 2 << 3);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, RT9759_REG_CTRL, RT9759_RSEN_2MOHM, 0);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, RT9759_REG_STAT_FLAG, BIT(4) | BIT(3),
				BIT(4) | BIT(3));
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_rt9759_update(chg, RT9759_REG_CTRL, BIT(2), BIT(2));
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_read_u8(chg, chg->rt9759_addr, RT9759_REG_FLT_FLAG, &v);
	return ret;
}

static int pm8150b_fast_charge_rt9759_set_enable(struct pm8150b_fast_charge *chg, bool enable)
{
	u8 val;
	int ret;

	ret = pm8150b_fast_charge_rt9759_update(chg, RT9759_REG_CHRG_CTL,
				RT9759_CHARGE_EN_BIT,
				enable ? RT9759_CHARGE_EN_BIT : 0);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_read_u8(chg, chg->rt9759_addr, RT9759_REG_CHRG_CTL, &val);
	if (ret)
		return ret;
	if (!!(val & RT9759_CHARGE_EN_BIT) != enable)
		return -EIO;
	return 0;
}

static int pm8150b_fast_charge_rt9759_read_status(struct pm8150b_fast_charge *chg,
				  struct pm8150b_fast_charge_rt9759_info *info)
{
	s16 raw;
	u8 chrg_ctl;
	int ret;

	memset(info, 0, sizeof(*info));
	ret = pm8150b_fast_charge_read_u8(chg, chg->rt9759_addr, RT9759_REG_CHRG_CTL,
			  &chrg_ctl);
	if (ret)
		return ret;
	info->enabled = !!(chrg_ctl & RT9759_CHARGE_EN_BIT);
	ret = pm8150b_fast_charge_read_u8(chg, chg->rt9759_addr, RT9759_REG_FLT_FLAG,
			  &info->fault_flag);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_read_u8(chg, chg->rt9759_addr, RT9759_REG_CONVERTER_STATE,
			  &info->converter_state);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_read_word(chg, chg->rt9759_addr, RT9759_REG_IBUS_ADC, &raw);
	if (ret)
		return ret;
	info->ibus_ma = (int)raw;
	ret = pm8150b_fast_charge_read_word(chg, chg->rt9759_addr, RT9759_REG_VBUS_ADC, &raw);
	if (ret)
		return ret;
	info->vbus_mv = (int)raw;
	ret = pm8150b_fast_charge_read_word(chg, chg->rt9759_addr, RT9759_REG_VOUT_ADC, &raw);
	if (ret)
		return ret;
	info->vout_mv = (int)raw;
	ret = pm8150b_fast_charge_read_word(chg, chg->rt9759_addr, RT9759_REG_VBAT_ADC, &raw);
	if (ret)
		return ret;
	info->vbat_mv = (int)raw;
	ret = pm8150b_fast_charge_read_word(chg, chg->rt9759_addr, RT9759_REG_IBAT_ADC, &raw);
	if (ret)
		return ret;
	info->ibat_ma = (int)raw;
	ret = pm8150b_fast_charge_read_word(chg, chg->rt9759_addr, RT9759_REG_TDIE_ADC, &raw);
	if (ret)
		return ret;
	info->tdie_c = ((int)raw & 0x01ff) / 2;
	return 0;
}


static int pm8150b_fast_charge_scp_read_reg(struct pm8150b_fast_charge *chg, u8 reg, u8 *val)
{
	int ret;

	ret = pm8150b_fast_charge_accp_read(chg, reg, val);
	if (ret)
		dev_dbg(chg->dev, "SCP 读 0x%02x 失败：%d\n", reg, ret);
	return ret;
}

static int pm8150b_fast_charge_scp_write_reg(struct pm8150b_fast_charge *chg, u8 reg, u8 val)
{
	int ret;

	ret = pm8150b_fast_charge_accp_write(chg, reg, val);
	if (ret)
		dev_dbg(chg->dev, "SCP 写 0x%02x=0x%02x 失败：%d\n", reg, val,
			ret);
	return ret;
}

static int pm8150b_fast_charge_scp_set_voltage(struct pm8150b_fast_charge *chg, int mv)
{
	int ret;

	if (mv > 5500) {
		u8 hi = (mv >> 8) & 0xff;
		u8 lo = mv & 0xff;

		ret = pm8150b_fast_charge_scp_write_reg(chg, SCP_REG_VSET_H, hi);
		if (ret)
			return ret;
		return pm8150b_fast_charge_scp_write_reg(chg, SCP_REG_VSET_L, lo);
	}
	if (mv < 3000)
		mv = 3000;
	if (mv > 5500)
		mv = 5500;
	return pm8150b_fast_charge_scp_write_reg(chg, SCP_REG_VSSET,
				 (mv - 3000) / 10);
}

static int pm8150b_fast_charge_scp_get_voltage(struct pm8150b_fast_charge *chg, int *mv)
{
	u8 hi, lo;
	int ret;

	ret = pm8150b_fast_charge_scp_read_reg(chg, SCP_REG_READ_VOUT_H, &hi);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_scp_read_reg(chg, SCP_REG_READ_VOUT_L, &lo);
	if (ret)
		return ret;
	*mv = ((int)hi << 8) | lo;
	return 0;
}

static int pm8150b_fast_charge_scp_set_current(struct pm8150b_fast_charge *chg, int ma)
{
	int value;

	value = (ma + chg->scp_ierr) / 50;
	if (value < 1)
		value = 1;
	if (value > 255)
		value = 255;
	return pm8150b_fast_charge_scp_write_reg(chg, SCP_REG_ISSET, (u8)value);
}

static int pm8150b_fast_charge_scp_get_current(struct pm8150b_fast_charge *chg, int *ma)
{
	u8 val;
	int ret;

	ret = pm8150b_fast_charge_scp_read_reg(chg, SCP_REG_READ_IOUT, &val);
	if (ret)
		return ret;
	*ma = val * 50;
	return 0;
}

static int pm8150b_fast_charge_scp_get_temp(struct pm8150b_fast_charge *chg, int *inside, int *port)
{
	u8 val;
	int ret;

	ret = pm8150b_fast_charge_scp_read_reg(chg, SCP_REG_INSIDE_TEMP, &val);
	if (ret)
		return ret;
	*inside = val;
	ret = pm8150b_fast_charge_scp_read_reg(chg, SCP_REG_PORT_TEMP, &val);
	if (ret)
		return ret;
	*port = val;
	return 0;
}

static int pm8150b_fast_charge_scp_init_adapter(struct pm8150b_fast_charge *chg)
{
	u8 val;
	int ret;

	ret = pm8150b_fast_charge_scp_read_reg(chg, SCP_REG_CTRL0, &val);
	if (ret)
		return ret;
	val |= SCP_OUTPUT_MODE_BIT;
	ret = pm8150b_fast_charge_scp_write_reg(chg, SCP_REG_CTRL0, val);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_scp_write_reg(chg, SCP_REG_VSET_BOUND_H,
				(DC_MAX_ADAPTER_MV >> 8) & 0xff);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_scp_write_reg(chg, SCP_REG_VSET_BOUND_L,
				DC_MAX_ADAPTER_MV & 0xff);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_scp_write_reg(chg, SCP_REG_ISET_BOUND_H, 0x13);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_scp_write_reg(chg, SCP_REG_ISET_BOUND_L, 0x88);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_scp_set_voltage(chg, 5000);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_scp_read_reg(chg, SCP_REG_CTRL1, &val);
	if (ret)
		return ret;
	val = (val & ~0x07) |
	      ((DC_SCP_WATCHDOG_S * 2) & 0x07);
	ret = pm8150b_fast_charge_scp_write_reg(chg, SCP_REG_CTRL1, val);
	if (ret)
		return ret;
	chg->scp_ierr = 0;
	if (!pm8150b_fast_charge_scp_read_reg(chg, SCP_REG_MAX_IEER, &val)) {
		unsigned int a = (val >> 7) & 1;
		unsigned int b = val & 0x7f;

		chg->scp_ierr = (a ? 10 : 1) * b;
	}
	return 0;
}

static int pm8150b_fast_charge_scp_kick_watchdog(struct pm8150b_fast_charge *chg)
{
	u8 val;
	int ret;

	ret = pm8150b_fast_charge_scp_read_reg(chg, SCP_REG_CTRL1, &val);
	if (ret)
		return ret;
	val = (val & ~0x07) | ((DC_SCP_WATCHDOG_S * 2) & 0x07);
	return pm8150b_fast_charge_scp_write_reg(chg, SCP_REG_CTRL1, val);
}

static int pm8150b_fast_charge_scp_restore_default(struct pm8150b_fast_charge *chg)
{
	int i, mv = 0;
	u16 vendor_id = 0;
	u8 val, hi = 0, lo = 0;
	int ret;

	ret = pm8150b_fast_charge_scp_set_voltage(chg, 5000);
	if (ret)
		return ret;
	for (i = 0; i < 10; i++) {
		msleep(20);
		if (!pm8150b_fast_charge_scp_get_voltage(chg, &mv) && mv <= 6000)
			break;
	}
	if (i == 10) {
		dev_warn(chg->dev, "SCP 适配器电压未回落到 5V：%dmV\n", mv);
		return -ETIMEDOUT;
	}
	if (!pm8150b_fast_charge_scp_read_reg(chg, SCP_REG_VENDOR_H, &hi) &&
	    !pm8150b_fast_charge_scp_read_reg(chg, SCP_REG_VENDOR_L, &lo))
		vendor_id = ((u16)hi << 8) | lo;
	ret = pm8150b_fast_charge_scp_read_reg(chg, SCP_REG_CTRL0, &val);
	if (ret)
		return ret;
	val &= ~SCP_OUTPUT_MODE_BIT;
	ret = pm8150b_fast_charge_scp_write_reg(chg, SCP_REG_CTRL0, val);
	if (ret)
		return ret;
	if (vendor_id == SCP_VENDOR_IWATT)
		pm8150b_fast_charge_scp_write_reg(chg, SCP_REG_CTRL0,
				  val | SCP_RESET_BIT);
	msleep(50);
	pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_ACCP_CMD,
		     RT8979_ACCP_CMD_WR);
	pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_ACCP_ADDR, 0x00);
	return 0;
}

static int pm8150b_fast_charge_scp_adapter_max_ma(int vset)
{
	if (vset < 5500)
		return 2250;
	if (vset < 9000)
		return 2500;
	if (vset < 10500)
		return 2250;
	return 1500;
}

static void pm8150b_fast_charge_scp_abort_fast(struct pm8150b_fast_charge *chg, const char *reason)
{
	bool was = READ_ONCE(chg->scp_active);

	pm8150b_fast_charge_rt9759_set_enable(chg, false);
	WRITE_ONCE(chg->scp_active, false);
	chg->scp_attempted = true;
	chg->scp_done = true;
	chg->probe_state = PM8150B_FAST_CHARGE_PROBE_DONE;
	if (was) {
		pm8150b_fast_charge_notify_status(chg);
		dev_info(chg->dev, "SCP 直充退出：%s\n", reason);
	}
}

static void pm8150b_fast_charge_scp_stop_locked(struct pm8150b_fast_charge *chg, const char *reason)
{
	bool was = READ_ONCE(chg->scp_active);
	int ret;

	pm8150b_fast_charge_rt9759_set_enable(chg, false);
	ret = pm8150b_fast_charge_scp_restore_default(chg);
	if (ret) {
		chg->buck_blocked = true;
		dev_warn(chg->dev, "SCP 适配器复位失败：%d，保持 HIZ\n", ret);
	}
	WRITE_ONCE(chg->scp_active, false);
	chg->scp_attempted = true;
	chg->scp_done = true;
	chg->probe_state = PM8150B_FAST_CHARGE_PROBE_DONE;
	if (was) {
		pm8150b_fast_charge_notify_status(chg);
		dev_info(chg->dev, "SCP 直充停止：%s\n", reason);
	}
}

static int pm8150b_fast_charge_scp_measure_path_resistance(struct pm8150b_fast_charge *chg, int *mohm)
{
	int i, ret, sum = 0;

	for (i = 0; i < DC_PATH_RES_SAMPLE_COUNT; i++) {
		struct pm8150b_fast_charge_rt9759_info info;
		int vadp, r;

		ret = pm8150b_fast_charge_scp_get_voltage(chg, &vadp);
		if (ret)
			return ret;
		ret = pm8150b_fast_charge_rt9759_read_status(chg, &info);
		if (ret)
			return ret;
		if (info.ibus_ma <= 0 || info.vbus_mv <= 0)
			return -EIO;
		r = (vadp - info.vbus_mv) * 1000 / info.ibus_ma;
		if (r < 0)
			r = -r;
		sum += r;
		if (i + 1 < DC_PATH_RES_SAMPLE_COUNT)
			msleep(20);
	}
	*mohm = sum / DC_PATH_RES_SAMPLE_COUNT;
	return 0;
}

static int pm8150b_fast_charge_scp_start(struct pm8150b_fast_charge *chg, const struct pm8150b_fast_charge_batt *batt)
{
	int vset, iset = DC_INIT_ISET_MA;
	int vbat_mv, ibus = 0, iadapt, max_vset = DC_MAX_ADAPTER_MV;
	int rpath = 0;
	bool raised = false;
	int i, ret;

	vbat_mv = batt->voltage_mv;
	if (batt->temp_decic < DC_BAT_TEMP_MIN_DECIC ||
	    batt->temp_decic >= DC_BAT_TEMP_MAX_DECIC ||
	    vbat_mv < DC_BAT_MIN_MV || vbat_mv >= DC_BAT_MAX_MV ||
	    batt->capacity >= 99) {
		dev_info(chg->dev, "SCP 直充条件不满足：Vbat=%dmV T=%d\n",
			 vbat_mv, batt->temp_decic);
		return -EINVAL;
	}
	ret = pm8150b_fast_charge_rt9759_check_id(chg);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_smb_set_hiz(chg, true);
	if (ret)
		return ret;
	chg->buck_valid = false;
	msleep(100);

	ret = pm8150b_fast_charge_scp_init_adapter(chg);
	if (ret)
		goto restore;
	vset = DC_INIT_ADAPTER_VSET_MV;
	raised = true;
	ret = pm8150b_fast_charge_scp_set_voltage(chg, vset);
	if (ret)
		goto restore;
	ret = pm8150b_fast_charge_scp_set_current(chg, iset);
	if (ret)
		goto restore;
	chg->scp_vset = vset;
	chg->scp_iset = iset;
	msleep(500);

	{
		int vadp = 0;

		ret = pm8150b_fast_charge_scp_get_voltage(chg, &vadp);
		if (ret)
			goto restore;
		if (abs(vadp - vset) > 500) {
			dev_warn(chg->dev,
				 "SCP 电压精度失败：Vset=%d Vadp=%d\n",
				 vset, vadp);
			ret = -EIO;
			goto restore;
		}
	}
	ret = pm8150b_fast_charge_scp_get_current(chg, &iadapt);
	if (ret)
		goto restore;
	if (iadapt > DC_ADAPTER_LEAK_MA) {
		dev_warn(chg->dev, "SCP 漏电检查失败：Iadp=%d\n", iadapt);
		ret = -EIO;
		goto restore;
	}

	vset = clamp(vbat_mv * 2 + DC_INIT_DELTA_MV, 5500, max_vset);
	ret = pm8150b_fast_charge_scp_set_voltage(chg, vset);
	if (ret)
		goto restore;
	chg->scp_vset = vset;
	msleep(50);

	ret = pm8150b_fast_charge_rt9759_config(chg);
	if (ret)
		goto restore;
	ret = pm8150b_fast_charge_rt9759_set_enable(chg, true);
	if (ret)
		goto disable_pump;
	for (i = 0; i <= DC_RAMP_MAX_STEPS; i++) {
		struct pm8150b_fast_charge_rt9759_info info;

		ret = pm8150b_fast_charge_rt9759_read_status(chg, &info);
		if (ret)
			goto disable_pump;
		if (!info.enabled) {
			ret = -EIO;
			goto disable_pump;
		}
		if (info.fault_flag & RT9759_FLT_FLAG_CRITICAL ||
		    info.converter_state & RT9759_CONVERTER_CRITICAL) {
			dev_warn(chg->dev,
				 "RT9759 故障：FLT=0x%02x CONV=0x%02x\n",
				 info.fault_flag, info.converter_state);
			ret = -EIO;
			goto disable_pump;
		}
		ibus = info.ibus_ma;
		if (ibus >= DC_MIN_OPEN_IBUS_MA)
			break;
		if (i == DC_RAMP_MAX_STEPS || vset >= max_vset)
			break;
		vset = min(vset + DC_VSTEP_MV, max_vset);
		ret = pm8150b_fast_charge_scp_set_voltage(chg, vset);
		if (ret)
			goto disable_pump;
		usleep_range(DC_RAMP_STEP_DELAY_US,
			     DC_RAMP_STEP_DELAY_US + 200);
	}
	if (ibus < DC_MIN_OPEN_IBUS_MA) {
		dev_warn(chg->dev, "SCP 直充通路打开失败：Ibus=%d Vset=%d\n",
			 ibus, vset);
		ret = -EIO;
		goto disable_pump;
	}

	ret = pm8150b_fast_charge_scp_measure_path_resistance(chg, &rpath);
	if (ret)
		goto disable_pump;
	if (rpath > DC_FULL_PATH_RES_MAX_MOHM) {
		dev_warn(chg->dev, "SCP 通路电阻过高：Rpath=%dmOhm\n", rpath);
		ret = -ERANGE;
		goto disable_pump;
	}
	if (rpath < DC_PATH_RES_LOW_MOHM)
		chg->scp_resist_max_ma = DC_PATH_RES_LOW_CUR_MA;
	else
		chg->scp_resist_max_ma = DC_PATH_RES_MID_CUR_MA;
	chg->scp_cable_max_ma = DC_CABLE_MAX_CURRENT_MA;
	chg->scp_vset = vset;
	chg->scp_iset = iset;
	chg->scp_iatemp = 0;
	chg->scp_stage = 0;
	chg->scp_start_jiffies = jiffies;
	chg->scp_regulate_jiffies = jiffies;
	chg->scp_wtd_jiffies = jiffies;
	chg->last_log_jiffies = jiffies;
	WRITE_ONCE(chg->scp_active, true);
	chg->scp_attempted = true;
	chg->scp_done = false;
	pm8150b_fast_charge_notify_status(chg);
	dev_info(chg->dev,
		 "SCP 直充启动：Vbat=%d Vset=%d Iset=%d Ibus=%d Rpath=%dmOhm\n",
		 vbat_mv, vset, iset, ibus, rpath);
	return 0;

disable_pump:
	pm8150b_fast_charge_rt9759_set_enable(chg, false);
restore:
	if (raised) {
		ret = pm8150b_fast_charge_scp_restore_default(chg);
		if (ret) {
			chg->buck_blocked = true;
			dev_warn(chg->dev, "SCP 直充失败且适配器复位失败：%d\n",
				 ret);
		}
	} else {
		pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_ACCP_CMD,
			     RT8979_ACCP_CMD_WR);
		pm8150b_fast_charge_write_u8(chg, chg->rt8979_addr, RT8979_REG_ACCP_ADDR, 0);
	}
	chg->scp_attempted = true;
	chg->scp_done = true;
	return -EIO;
}

static int pm8150b_fast_charge_scp_regulate(struct pm8150b_fast_charge *chg,
			    const struct pm8150b_fast_charge_batt *batt, bool *stop,
			    const char **reason)
{
	static const struct {
		int volt_mv;
		int cur_high_ma;
		int cur_low_ma;
	} stages[] = {
		{ 4130, 5000, 4000 },
		{ 4220, 5000, 4000 },
		{ 4280, 4000, 2800 },
		{ 4420, 2800, 1200 },
	};
	struct pm8150b_fast_charge_rt9759_info info;
	int vadp = 0, iadp = 0, t_inside = 0, t_port = 0;
	int vbat_mv, ibat_ma, vset, iset, adp_max, ibat_high;
	int idx = 0, cur_stage = 0, i, ret;
	int delta_err, vstep = DC_VSTEP_MV;
	bool odd;

	*stop = false;
	ret = pm8150b_fast_charge_rt9759_read_status(chg, &info);
	if (ret) {
		*stop = true;
		*reason = "RT9759 读取失败";
		return ret;
	}
	if (!info.enabled) {
		*stop = true;
		*reason = "RT9759 已关闭";
		return -EIO;
	}
	if ((info.fault_flag & RT9759_FLT_FLAG_CRITICAL) ||
	    (info.converter_state & RT9759_CONVERTER_CRITICAL)) {
		*stop = true;
		*reason = "RT9759 故障";
		dev_warn(chg->dev, "RT9759 FLT=0x%02x CONV=0x%02x\n",
			 info.fault_flag, info.converter_state);
		return -EIO;
	}
	ret = pm8150b_fast_charge_scp_get_voltage(chg, &vadp);
	if (ret)
		goto read_fail;
	ret = pm8150b_fast_charge_scp_get_current(chg, &iadp);
	if (ret)
		goto read_fail;
	ret = pm8150b_fast_charge_scp_get_temp(chg, &t_inside, &t_port);
	if (ret)
		goto read_fail;

	vbat_mv = batt->voltage_mv;
	if (vbat_mv <= 0)
		vbat_mv = info.vbat_mv;
	ibat_ma = info.ibat_ma;
	if (ibat_ma <= 0)
		ibat_ma = batt->current_ma;
	if (ibat_ma < 0)
		ibat_ma = 0;
	if (ibat_ma > 6500 || info.ibus_ma > 2800) {
		*stop = true;
		*reason = "直充电流过流";
		return 0;
	}
	if (vbat_mv < DC_BAT_MIN_MV || vbat_mv >= DC_BAT_MAX_MV ||
	    batt->capacity >= 99) {
		*stop = true;
		*reason = "电池电压或容量到达边界";
		return 0;
	}
	if (batt->temp_decic < DC_BAT_TEMP_MIN_DECIC ||
	    batt->temp_decic >= DC_BAT_TEMP_MAX_DECIC) {
		*stop = true;
		*reason = "电池温度超出直充区间";
		return 0;
	}
	if (info.tdie_c >= DC_MAX_TEMP_C || t_inside >= DC_MAX_TEMP_C ||
	    t_port >= DC_MAX_TEMP_C) {
		*stop = true;
		*reason = "适配器或电荷泵温度过高";
		return 0;
	}
	if (vadp > DC_ADAPTER_ABS_MAX_MV || vadp < 4000 || iadp > 2600) {
		*stop = true;
		*reason = "适配器输出越界";
		return 0;
	}
	if (info.ibus_ma < 50) {
		*stop = true;
		*reason = "电荷泵输入电流消失";
		return 0;
	}

	for (i = ARRAY_SIZE(stages) - 1; i >= 0; i--) {
		if (vbat_mv >= stages[i].volt_mv &&
		    ibat_ma <= stages[i].cur_low_ma) {
			cur_stage = 2 * i + 2;
			break;
		}
		if (vbat_mv >= stages[i].volt_mv) {
			cur_stage = 2 * i + 1;
			break;
		}
	}
	if (cur_stage < chg->scp_stage)
		cur_stage = chg->scp_stage;
	if (time_after(jiffies, chg->scp_start_jiffies +
		       msecs_to_jiffies(DC_FIRST_CC_STAGE_MS)) &&
	    cur_stage < 2)
		cur_stage = 2;
	if (cur_stage >= 2 * (int)ARRAY_SIZE(stages)) {
		*stop = true;
		*reason = "直充分段完成";
		return 0;
	}
	chg->scp_stage = cur_stage;
	idx = cur_stage / 2;
	odd = cur_stage % 2;

	vset = chg->scp_vset;
	iset = chg->scp_iset;
	adp_max = pm8150b_fast_charge_scp_adapter_max_ma(vset);
	if (adp_max > DC_MAX_ADAPTER_MA)
		adp_max = DC_MAX_ADAPTER_MA;
	ibat_high = stages[idx].cur_high_ma;
	if (ibat_high > adp_max * 2)
		ibat_high = adp_max * 2;
	if (chg->scp_resist_max_ma > 0 &&
	    ibat_high > chg->scp_resist_max_ma)
		ibat_high = chg->scp_resist_max_ma;
	if (chg->scp_cable_max_ma > 0 &&
	    ibat_high > chg->scp_cable_max_ma)
		ibat_high = chg->scp_cable_max_ma;
	delta_err = (vset >= 9000 && adp_max <= 2250) ?
		DC_DELTA_ERR_HIGH_MA : DC_DELTA_ERR_MA;

	if (odd) {
		if (vbat_mv > stages[idx].volt_mv) {
			vset += 2 * (stages[idx].volt_mv - vbat_mv);
			goto write_voltage;
		}
		if (iadp > ibat_high / 2) {
			vset -= vstep;
			goto write_voltage;
		}
		if (ibat_ma > ibat_high) {
			vset -= vstep;
			goto write_voltage;
		}
		if (ibat_ma > ibat_high - delta_err)
			goto log_only;
		if (iset < (ibat_high - 1000) / 2) {
			iset += 500;
			goto write_current;
		}
		if (iset < ibat_high / 2) {
			iset = ibat_high / 2;
			goto write_current;
		}
		if (iadp < (ibat_high - delta_err) / 2) {
			vset += vstep;
			goto write_voltage;
		}
	} else {
		if (iadp > ibat_high / 2) {
			vset -= vstep;
			goto write_voltage;
		}
		if (ibat_ma > ibat_high) {
			vset -= vstep;
			goto write_voltage;
		}
		if (ibat_ma > ibat_high - delta_err)
			goto log_only;
		if (iset < (ibat_high - 1000) / 2) {
			iset += 500;
			goto write_current;
		}
		if (iset < ibat_high / 2) {
			iset = ibat_high / 2;
			goto write_current;
		}
		if (iadp < (ibat_high - delta_err) / 2) {
			vset += vstep;
			goto write_voltage;
		}
	}
	goto log_only;

write_current:
	iset = clamp(iset, 500, adp_max);
	ret = pm8150b_fast_charge_scp_set_current(chg, iset);
	if (ret) {
		*stop = true;
		*reason = "设置适配器电流失败";
		return ret;
	}
	chg->scp_iset = iset;
	goto log_only;

write_voltage:
	{
		int min_vset = max(5500, vbat_mv * 2 + 200);

		vset = clamp(vset, min_vset, DC_MAX_ADAPTER_MV);
	}
	ret = pm8150b_fast_charge_scp_set_voltage(chg, vset);
	if (ret) {
		*stop = true;
		*reason = "设置适配器电压失败";
		return ret;
	}
	chg->scp_vset = vset;

log_only:
	if (time_after(jiffies, chg->last_log_jiffies +
		       msecs_to_jiffies(DC_LOG_INTERVAL_MS))) {
		chg->last_log_jiffies = jiffies;
		dev_info(chg->dev,
			 "SCP: Vbat=%d Ibat=%d Vbus=%d Ibus=%d Vadp=%d Iadp=%d Vset=%d Iset=%d stage=%d Tbat=%d Tdie=%d Tins=%d Tport=%d\n",
			 vbat_mv, ibat_ma, info.vbus_mv, info.ibus_ma, vadp,
			 iadp, chg->scp_vset, chg->scp_iset, chg->scp_stage,
			 batt->temp_decic, info.tdie_c, t_inside, t_port);
	}
	return 0;

read_fail:
	*stop = true;
	*reason = "SCP 寄存器读取失败";
	return ret;
}


static int pm8150b_fast_charge_fcp_restore_5v(struct pm8150b_fast_charge *chg)
{
	u8 val;
	int ret;

	ret = pm8150b_fast_charge_apply_buck(chg, 5000, SMB5_ICL_MIN_MA,
			     SMB5_ALLOW_CONTINUOUS);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_accp_write(chg, FCP_REG_VOUT_CONFIG, 5000 / 100);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_accp_read(chg, FCP_REG_VOUT_CONFIG, &val);
	if (ret || val != 5000 / 100)
		return -EIO;
	ret = pm8150b_fast_charge_accp_write(chg, FCP_REG_OUTPUT_CTL, 1);
	if (ret)
		return ret;
	msleep(50);
	return 0;
}

static int pm8150b_fast_charge_fcp_start(struct pm8150b_fast_charge *chg)
{
	u8 caps = 0, pwr = 0, val = 0;
	int max_power_mw, ma, ret;
	bool raised = false;

	ret = pm8150b_fast_charge_accp_read(chg, FCP_REG_CAPABILITIES, &caps);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_accp_read(chg, FCP_REG_MAX_POWER, &pwr);
	if (ret)
		return ret;
	if (caps == 0 || caps > 2) {
		dev_warn(chg->dev, "FCP 电压能力异常：0x%02x\n", caps);
		return -EINVAL;
	}
	max_power_mw = pwr * FCP_MAX_POWER_STEP_MW;
	if (max_power_mw <= 0)
		return -EINVAL;
	ma = clamp((max_power_mw / 9000) * 1000, 500, 2000);
	ret = pm8150b_fast_charge_apply_buck(chg, 5000, SMB5_ICL_MIN_MA,
			     SMB5_ALLOW_CONTINUOUS);
	if (ret)
		return ret;
	ret = pm8150b_fast_charge_accp_write(chg, FCP_REG_VOUT_CONFIG, 9000 / 100);
	if (ret)
		return ret;
	raised = true;
	ret = pm8150b_fast_charge_accp_read(chg, FCP_REG_VOUT_CONFIG, &val);
	if (ret || val != 9000 / 100) {
		ret = -EIO;
		goto fail;
	}
	ret = pm8150b_fast_charge_accp_write(chg, FCP_REG_OUTPUT_CTL, 1);
	if (ret)
		goto fail;
	msleep(20);
	ret = pm8150b_fast_charge_apply_buck(chg, 9000, ma, SMB5_ALLOW_9V);
	if (ret)
		goto fail;
	chg->fcp_max_ma = ma;
	dev_info(chg->dev, "FCP 9V 启动：Imax=%dmA Pmax=%dmW\n", ma,
		 max_power_mw);
	return 0;

fail:
	if (raised) {
		int restore_ret = pm8150b_fast_charge_fcp_restore_5v(chg);

		if (restore_ret)
			chg->buck_blocked = true;
	}
	return ret;
}

static void pm8150b_fast_charge_fcp_stop(struct pm8150b_fast_charge *chg, const char *reason)
{
	bool was = chg->fcp_active;
	int ret;

	if (!was)
		return;
	chg->fcp_active = false;
	ret = pm8150b_fast_charge_fcp_restore_5v(chg);
	if (ret) {
		chg->buck_blocked = true;
		dev_warn(chg->dev, "FCP 恢复 5V 失败：%d，保持 HIZ\n", ret);
	}
	chg->probe_state = PM8150B_FAST_CHARGE_PROBE_DONE;
	dev_info(chg->dev, "FCP 9V 退出：%s\n", reason);
}

static int pm8150b_fast_charge_classify_accp(struct pm8150b_fast_charge *chg,
			     const struct pm8150b_fast_charge_batt *batt)
{
	u8 val = 0;
	int ret;

	ret = pm8150b_fast_charge_accp_read(chg, SCP_REG_ADP_TYPE0, &val);
	if (!ret && (val & SCP_ADP_TYPE0_A_B_MASK) &&
	    (val & SCP_ADP_TYPE0_SC_BIT)) {
		dev_info(chg->dev, "检测到 SCP 适配器：TYPE0=0x%02x\n", val);
		ret = pm8150b_fast_charge_scp_start(chg, batt);
		if (!ret)
			return 0;
		dev_warn(chg->dev, "SCP 直充启动失败：%d\n", ret);
		return 0;
	}
	ret = pm8150b_fast_charge_accp_read(chg, SCP_REG_ADP_TYPE1, &val);
	if (ret) {
		dev_info(chg->dev, "0x80 不可读，按 FCP 处理\n");
		ret = pm8150b_fast_charge_fcp_start(chg);
		if (!ret) {
			chg->fcp_active = true;
			return 0;
		}
		dev_warn(chg->dev, "FCP 启动失败：%d\n", ret);
	}
	return 0;
}


static int pm8150b_fast_charge_ensure_psys(struct pm8150b_fast_charge *chg)
{
	if (!chg->battery_psy)
		chg->battery_psy = power_supply_get_by_name("battery");
	if (!chg->usb_psy)
		chg->usb_psy = power_supply_get_by_name("usb");
	if (!chg->battery_psy || !chg->usb_psy)
		return -EPROBE_DEFER;
	return 0;
}

static void pm8150b_fast_charge_buck_policy(struct pm8150b_fast_charge *chg,
			    const struct pm8150b_fast_charge_batt *batt, const struct pm8150b_fast_charge_pd *pd,
			    bool vbus_present)
{
	int mv = 5000, ma, fcc_ma, fv_mv;
	unsigned int allow = SMB5_ALLOW_DEFAULT;
	bool was_hiz = chg->hiz_known && chg->hiz;
	bool use_tcpm;
	int ret;

	if (chg->buck_blocked) {
		pm8150b_fast_charge_smb_set_hiz(chg, true);
		return;
	}
	if (!vbus_present) {
		pm8150b_fast_charge_smb_set_hiz(chg, true);
		return;
	}
	if (!pm8150b_fast_charge_jeita_profile(batt, &fcc_ma, &fv_mv)) {
		pm8150b_fast_charge_smb_set_hiz(chg, true);
		return;
	}
	ret = pm8150b_fast_charge_smb_set_profile(chg, fcc_ma, fv_mv);
	if (ret) {
		dev_err_ratelimited(chg->dev, "SMB5 配置充电区间失败：%d\n",
				    ret);
		pm8150b_fast_charge_smb_set_hiz(chg, true);
		return;
	}

	use_tcpm = pd->online &&
		   (pm8150b_fast_charge_pd_contract_active(pd) ||
		    (pd->current_ma > 0 &&
		     pd->usb_type != POWER_SUPPLY_USB_TYPE_C));
	if (use_tcpm) {
		if (pd->voltage_mv >= 8500) {
			mv = 9000;
			allow = SMB5_ALLOW_9V;
			ma = clamp(pd->current_ma > 0 ? pd->current_ma : 1500,
				   500, 1500);
		} else {
			mv = 5000;
			allow = SMB5_ALLOW_DEFAULT;
			ma = clamp(pd->current_ma > 0 ? pd->current_ma : 2000,
				   500, 2000);
		}
	} else {
		ma = pm8150b_fast_charge_bc12_limit_ma(chg);
	}
	ret = pm8150b_fast_charge_apply_buck(chg, mv, ma, allow);
	if (ret)
		dev_err_ratelimited(chg->dev,
				    "SMB5 配置输入失败：%d\n", ret);
	if (was_hiz != (chg->hiz_known && chg->hiz))
		pm8150b_fast_charge_notify_status(chg);
}

static int pm8150b_fast_charge_dpdm_set(struct pm8150b_fast_charge *chg, bool enable)
{
	int ret;

	if (chg->dpdm_enabled == enable)
		return 0;
	ret = enable ? regulator_enable(chg->dpdm_reg) :
		       regulator_disable(chg->dpdm_reg);
	if (ret) {
		dev_err(chg->dev, "切换 USB PHY dpdm 状态失败：%d\n", ret);
		return ret;
	}
	chg->dpdm_enabled = enable;
	return 0;
}

static void pm8150b_fast_charge_handle_disconnect(struct pm8150b_fast_charge *chg)
{
	if (READ_ONCE(chg->scp_active))
		pm8150b_fast_charge_scp_abort_fast(chg, "适配器移除");
	else if (chg->fcp_active) {
		chg->fcp_active = false;
		dev_info(chg->dev, "FCP 适配器移除\n");
	}
	pm8150b_fast_charge_rt9759_set_enable(chg, false);
	pm8150b_fast_charge_smb_set_hiz(chg, true);
	pm8150b_fast_charge_dpdm_set(chg, false);
	chg->adapter_online = false;
	chg->probe_state = PM8150B_FAST_CHARGE_PROBE_DONE;
	chg->bc12_type = PM8150B_FAST_CHARGE_BC12_UNKNOWN;
	chg->bc12_sdp_retries = 0;
	chg->bc12_nstd_retries = 0;
	chg->rt8979_init_ok = false;
	chg->buck_valid = false;
	chg->buck_blocked = false;
	chg->scp_attempted = false;
	chg->scp_done = false;
	chg->scp_stage = 0;
	chg->scp_resist_max_ma = 0;
	chg->scp_cable_max_ma = 0;
	chg->fcp_max_ma = 0;
	pm8150b_fast_charge_notify_status(chg);
}

static unsigned long pm8150b_fast_charge_work_once(struct pm8150b_fast_charge *chg)
{
	struct pm8150b_fast_charge_batt batt;
	struct pm8150b_fast_charge_pd pd;
	bool vbus_present = false;
	u8 irq_status = 0;
	bool rt_event;
	int ret;

	if (pm8150b_fast_charge_ensure_psys(chg))
		return DC_WORK_IDLE_MS;
	ret = pm8150b_fast_charge_read_battery(chg, &batt);
	if (ret) {
		dev_err_ratelimited(chg->dev, "读取电池信息失败：%d\n", ret);
		if (READ_ONCE(chg->scp_active))
			pm8150b_fast_charge_scp_abort_fast(chg, "电池信息读取失败");
		return 500;
	}
	ret = pm8150b_fast_charge_read_vbus_present(chg, &vbus_present);
	if (ret) {
		dev_err_ratelimited(chg->dev, "读取硬件 VBUS 状态失败：%d\n",
				    ret);
		return 500;
	}
	pm8150b_fast_charge_read_pd(chg, &pd);

	rt_event = false;
	if (!pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr, RT8979_REG_INT1, &irq_status)) {
		if ((irq_status & RT8979_INT_DETACH) &&
		    chg->adapter_online &&
		    time_after_eq(jiffies, chg->attach_jiffies +
				  msecs_to_jiffies(2000)))
			rt_event = true;
	} else {
	}

	if (!vbus_present) {
		if (chg->adapter_online || READ_ONCE(chg->scp_active) ||
		    chg->fcp_active || chg->probe_state != PM8150B_FAST_CHARGE_PROBE_DONE)
			pm8150b_fast_charge_handle_disconnect(chg);
		return DC_WORK_IDLE_MS;
	}

	if (!chg->adapter_online || rt_event) {
		if (chg->adapter_online) {
			if (READ_ONCE(chg->scp_active))
				pm8150b_fast_charge_scp_abort_fast(chg, "适配器重新插入");
			chg->fcp_active = false;
			pm8150b_fast_charge_rt9759_set_enable(chg, false);
		}
		chg->adapter_online = true;
		chg->attach_jiffies = jiffies;
		chg->probe_state = PM8150B_FAST_CHARGE_PROBE_BC12;
		chg->bc12_type = PM8150B_FAST_CHARGE_BC12_UNKNOWN;
		chg->bc12_sdp_retries = 0;
		chg->bc12_nstd_retries = 0;
		chg->rt8979_init_ok = false;
		chg->attach_retries = 0;
		chg->accp_polls = 0;
		chg->accp_restarted = false;
		chg->accp_checked = false;
		chg->buck_valid = false;
		chg->buck_blocked = false;
		chg->scp_attempted = false;
		chg->scp_done = false;
		chg->scp_stage = 0;
		chg->scp_resist_max_ma = 0;
		chg->scp_cable_max_ma = 0;
		chg->fcp_active = false;
		chg->fcp_max_ma = 0;
		ret = pm8150b_fast_charge_apply_buck(chg, 5000, SMB5_ICL_MIN_MA,
				     SMB5_ALLOW_CONTINUOUS);
		if (ret)
			dev_err_ratelimited(chg->dev,
					    "SMB5 进入检测档失败：%d\n", ret);
		pm8150b_fast_charge_dpdm_set(chg, true);
		ret = pm8150b_fast_charge_rt8979_prepare_attach(chg);
		if (ret) {
			chg->rt8979_init_ok = false;
			dev_warn(chg->dev, "RT8979 初始化失败：%d\n", ret);
		} else {
			chg->rt8979_init_ok = true;
		}
		dev_info(chg->dev, "适配器接入，开始 BC1.2 检测\n");
		return 200;
	}

	if (READ_ONCE(chg->scp_active)) {
		bool stop = false;
		const char *reason = "未知原因";

		if (time_after_eq(jiffies, chg->scp_wtd_jiffies +
				  msecs_to_jiffies(DC_SCP_WTD_KICK_MS))) {
			ret = pm8150b_fast_charge_scp_kick_watchdog(chg);
			if (ret)
				dev_dbg_ratelimited(chg->dev,
						    "SCP 适配器看门狗刷新失败：%d\n",
						    ret);
			chg->scp_wtd_jiffies = jiffies;
		}
		if (time_before(jiffies, chg->scp_regulate_jiffies +
				msecs_to_jiffies(DC_SCP_WORK_MS)))
			return DC_SCP_WORK_MS;
		ret = pm8150b_fast_charge_scp_regulate(chg, &batt, &stop, &reason);
		chg->scp_regulate_jiffies = jiffies;
		if (!stop && !ret)
			return DC_SCP_WORK_MS;
		if (stop || ret)
			pm8150b_fast_charge_scp_stop_locked(chg, reason);
	} else if (chg->fcp_active) {
		u8 st = 0;

		ret = pm8150b_fast_charge_accp_read(chg, FCP_REG_STATUS, &st);
		if (ret || (st & FCP_STATUS_FAULT_MASK)) {
			pm8150b_fast_charge_fcp_stop(chg, "FCP 适配器状态异常");
		} else if (batt.temp_decic < DC_BAT_TEMP_MIN_DECIC ||
			   batt.temp_decic >= DC_BAT_TEMP_MAX_DECIC) {
			pm8150b_fast_charge_fcp_stop(chg, "电池温度超出快充区间");
		} else {
			int ma = chg->fcp_max_ma;

			if (ma < 500)
				ma = 500;
			ret = pm8150b_fast_charge_apply_buck(chg, 9000, ma, SMB5_ALLOW_9V);
			if (ret) {
				pm8150b_fast_charge_fcp_stop(chg, "SMB5 9V 配置失败");
			} else {
				return DC_WORK_ACTIVE_MS;
			}
		}
	}

	if (chg->probe_state == PM8150B_FAST_CHARGE_PROBE_BC12) {
		unsigned long elapsed = jiffies - chg->attach_jiffies;

		if (!chg->rt8979_init_ok) {
			ret = pm8150b_fast_charge_rt8979_prepare_attach(chg);
			if (!ret) {
				chg->rt8979_init_ok = true;
			} else if (++chg->attach_retries < 5) {
				return 200;
			} else {
				chg->probe_state = PM8150B_FAST_CHARGE_PROBE_DONE;
				dev_warn(chg->dev,
					 "RT8979 初始化重试耗尽，仅使用降压通路\n");
				goto buck_policy;
			}
		}
		if (time_before(jiffies, chg->attach_jiffies +
				msecs_to_jiffies(DC_SETTLE_MS)))
			return 200;
		chg->bc12_type = pm8150b_fast_charge_rt8979_detect_bc12(chg);
		if (chg->bc12_type == PM8150B_FAST_CHARGE_BC12_PENDING &&
		    elapsed < msecs_to_jiffies(DC_BC12_TIMEOUT_MS))
			return 200;
		if (chg->bc12_type == PM8150B_FAST_CHARGE_BC12_PENDING) {
			chg->bc12_type = PM8150B_FAST_CHARGE_BC12_UNKNOWN;
			chg->bc12_sdp_retries = 0;
			chg->bc12_nstd_retries = 0;
			pm8150b_fast_charge_rt8979_set_dcd_timeout(chg,
						   RT8979_DCD_TIMEOUT_600MS);
		}
		dev_info(chg->dev, "BC1.2 类型：%d\n", chg->bc12_type);
		if (chg->bc12_type == PM8150B_FAST_CHARGE_BC12_DCP) {
			if (pm8150b_fast_charge_pd_ready(&pd)) {
				pm8150b_fast_charge_skip_accp_for_pd(chg, "PD 合同有效");
				goto buck_policy;
			}
			chg->probe_state = PM8150B_FAST_CHARGE_PROBE_ACCP;
			chg->accp_polls = 0;
			chg->accp_restarted = false;
			ret = pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr,
					    RT8979_REG_MUIC_CTRL2,
					    RT8979_SCP_EN_BIT,
					    RT8979_SCP_EN_BIT);
			if (ret)
				dev_warn(chg->dev,
					 "RT8979 ACCP 使能失败：%d\n", ret);
			ret = pm8150b_fast_charge_update_u8(chg, chg->rt8979_addr,
					    RT8979_REG_USBCHGEN,
					    RT8979_USBCHGEN_BIT,
					    RT8979_USBCHGEN_BIT);
			if (ret)
				dev_warn(chg->dev,
					 "RT8979 ACCP 检测使能失败：%d\n", ret);
			return 200;
		}
		ret = pm8150b_fast_charge_rt8979_release_bc12(chg);
		if (ret)
			dev_warn(chg->dev, "RT8979 释放 BC1.2 通路失败：%d\n",
				 ret);
		pm8150b_fast_charge_dpdm_set(chg, false);
		chg->probe_state = PM8150B_FAST_CHARGE_PROBE_DONE;
	}

	if (chg->probe_state == PM8150B_FAST_CHARGE_PROBE_ACCP) {
		u8 dt4 = 0, st = 0;

		if (pm8150b_fast_charge_pd_ready(&pd)) {
			pm8150b_fast_charge_skip_accp_for_pd(chg, "PD 合同已建立");
			goto buck_policy;
		}
		ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr, 0x0f, &dt4);
		if (!ret)
			ret = pm8150b_fast_charge_read_u8(chg, chg->rt8979_addr,
					  RT8979_REG_ACCP_STATUS, &st);
		if (!ret && (dt4 & RT8979_ACCP_CHARGER_BIT) &&
		    (st & RT8979_ACCP_STATUS_MASK) ==
		    RT8979_ACCP_STATUS_GOOD) {
			pm8150b_fast_charge_read_pd(chg, &pd);
			if (pm8150b_fast_charge_pd_ready(&pd)) {
				pm8150b_fast_charge_skip_accp_for_pd(chg, "PD 合同已建立");
				goto buck_policy;
			}
			ret = pm8150b_fast_charge_rt8979_prepare_accp_comm(chg);
			if (!ret)
				ret = pm8150b_fast_charge_classify_accp(chg, &batt);
			else
				dev_warn(chg->dev,
					 "RT8979 ACCP 通信初始化失败：%d\n",
					 ret);
			chg->probe_state = PM8150B_FAST_CHARGE_PROBE_DONE;
			chg->accp_checked = true;
			if (READ_ONCE(chg->scp_active))
				return DC_SCP_WORK_MS;
			if (chg->fcp_active)
				return DC_WORK_ACTIVE_MS;
		} else {
			if (!chg->accp_restarted) {
				ret = pm8150b_fast_charge_rt8979_restart_accp(chg);
				chg->accp_restarted = true;
				if (!ret)
					return 200;
				dev_warn(chg->dev,
					 "RT8979 ACCP 重检失败：%d\n", ret);
			}
			if (++chg->accp_polls < 20)
				return 150;
			chg->probe_state = PM8150B_FAST_CHARGE_PROBE_DONE;
			chg->accp_checked = true;
			dev_info(chg->dev, "未检测到 ACCP 适配器\n");
		}
	}

buck_policy:
	pm8150b_fast_charge_buck_policy(chg, &batt, &pd, vbus_present);
	return DC_WORK_IDLE_MS;
}

static void pm8150b_fast_charge_work(struct work_struct *work)
{
	struct pm8150b_fast_charge *chg =
		container_of(work, struct pm8150b_fast_charge, work.work);
	unsigned long delay_ms;

	mutex_lock(&chg->lock);
	if (chg->stopping)
		goto out;
	delay_ms = pm8150b_fast_charge_work_once(chg);
	if (!chg->stopping)
		schedule_delayed_work(&chg->work,
				      msecs_to_jiffies(delay_ms));
out:
	mutex_unlock(&chg->lock);
}

static irqreturn_t pm8150b_fast_charge_rt8979_isr(int irq, void *data)
{
	struct pm8150b_fast_charge *chg = data;

	pm8150b_fast_charge_kick(chg, 0);
	return IRQ_HANDLED;
}

static int pm8150b_fast_charge_psy_notifier(struct notifier_block *nb, unsigned long event,
			    void *data)
{
	struct pm8150b_fast_charge *chg =
		container_of(nb, struct pm8150b_fast_charge, psy_nb);

	pm8150b_fast_charge_kick(chg, 0);
	return NOTIFY_OK;
}

static void pm8150b_fast_charge_put_adapter(void *data)
{
	i2c_put_adapter(data);
}

static void pm8150b_fast_charge_unreg_notifier(void *data)
{
	struct pm8150b_fast_charge *chg = data;

	power_supply_unreg_notifier(&chg->psy_nb);
}

static const enum power_supply_property pm8150b_fast_charge_psy_props[] = {
	POWER_SUPPLY_PROP_CHARGE_TYPE,
};

static int pm8150b_fast_charge_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *bus_np;
	struct power_supply_config psy_cfg = { };
	struct pm8150b_fast_charge *chg;
	u32 addr, float_raw;
	int irq, ret;

	chg = devm_kzalloc(dev, sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;
	chg->dev = dev;
	platform_set_drvdata(pdev, chg);
	mutex_init(&chg->lock);
	spin_lock_init(&chg->irq_lock);
	INIT_DELAYED_WORK(&chg->work, pm8150b_fast_charge_work);

	chg->regmap = dev_get_regmap(dev->parent, NULL);
	if (!chg->regmap)
		return dev_err_probe(dev, -ENODEV, "父设备缺少 SPMI regmap\n");

	ret = device_property_read_u32(dev, "strayloaf,rt8979-address", &addr);
	if (ret)
		return dev_err_probe(dev, ret, "缺少 strayloaf,rt8979-address\n");
	chg->rt8979_addr = addr;
	ret = device_property_read_u32(dev, "strayloaf,rt9759-address", &addr);
	if (ret)
		return dev_err_probe(dev, ret, "缺少 strayloaf,rt9759-address\n");
	chg->rt9759_addr = addr;

	chg->dpdm_reg = devm_regulator_get(dev, "dpdm");
	if (IS_ERR(chg->dpdm_reg))
		return dev_err_probe(dev, PTR_ERR(chg->dpdm_reg),
				     "缺少 USB PHY dpdm 调节器\n");

	bus_np = of_parse_phandle(dev->of_node, "i2c-bus", 0);
	if (!bus_np)
		return dev_err_probe(dev, -EINVAL, "缺少 i2c-bus 引用\n");
	chg->adapter = of_get_i2c_adapter_by_node(bus_np);
	of_node_put(bus_np);
	if (!chg->adapter)
		return -EPROBE_DEFER;
	ret = devm_add_action_or_reset(dev, pm8150b_fast_charge_put_adapter, chg->adapter);
	if (ret)
		return ret;

	irq = platform_get_irq_byname(pdev, "rt8979");
	if (irq < 0)
		return dev_err_probe(dev, irq, "缺少 RT8979 中断\n");
	chg->irq = irq;
	ret = devm_request_threaded_irq(dev, irq, NULL, pm8150b_fast_charge_rt8979_isr,
					IRQF_ONESHOT, "pm8150b-fast-charge-rt8979", chg);
	if (ret)
		return dev_err_probe(dev, ret, "申请 RT8979 中断失败\n");

	float_raw = (SMB5_FLOAT_VOLTAGE_MV - SMB5_FLOAT_MV_MIN) /
		    SMB5_FLOAT_STEP_MV;
	ret = regmap_write(chg->regmap, SMB5_CHGR_FLOAT_VOLTAGE_CFG,
			   float_raw);
	if (ret)
		return dev_err_probe(dev, ret, "写入 SMB5 浮充电压失败\n");
	ret = regmap_write(chg->regmap, SMB5_CHGR_FAST_CHARGE_CURRENT_CFG,
			   SMB5_FCC_MA / SMB5_FCC_STEP_MA);
	if (ret)
		return dev_err_probe(dev, ret, "写入 SMB5 充电电流失败\n");
	chg->charge_fcc_ma = SMB5_FCC_MA;
	chg->charge_fv_mv = SMB5_FLOAT_VOLTAGE_MV;
	ret = regmap_write(chg->regmap, SMB5_USBIN_ADAPTER_ALLOW_CFG,
			   SMB5_ADAPTER_ALLOW_5V_TO_9V);
	if (ret)
		return dev_err_probe(dev, ret,
				     "写入 SMB5 适配器许可配置失败\n");

	chg->psy_desc.name = "pm8150b-fast-charge";
	chg->psy_desc.type = POWER_SUPPLY_TYPE_USB;
	chg->psy_desc.properties = pm8150b_fast_charge_psy_props;
	chg->psy_desc.num_properties = ARRAY_SIZE(pm8150b_fast_charge_psy_props);
	chg->psy_desc.get_property = pm8150b_fast_charge_psy_get_property;
	psy_cfg.drv_data = chg;
	chg->psy = devm_power_supply_register(dev, &chg->psy_desc, &psy_cfg);
	if (IS_ERR(chg->psy))
		return dev_err_probe(dev, PTR_ERR(chg->psy),
				     "注册 pm8150b-fast-charge power_supply 失败\n");

	chg->psy_nb.notifier_call = pm8150b_fast_charge_psy_notifier;
	ret = power_supply_reg_notifier(&chg->psy_nb);
	if (ret)
		return dev_err_probe(dev, ret, "注册 power_supply 通知失败\n");
	ret = devm_add_action_or_reset(dev, pm8150b_fast_charge_unreg_notifier, chg);
	if (ret)
		return ret;

	schedule_delayed_work(&chg->work, 0);
	dev_info(dev, "DBY-W09 超级充电管理已注册\n");
	return 0;
}

static void pm8150b_fast_charge_remove(struct platform_device *pdev)
{
	struct pm8150b_fast_charge *chg = platform_get_drvdata(pdev);

	if (!chg)
		return;
	mutex_lock(&chg->lock);
	chg->stopping = true;
	mutex_unlock(&chg->lock);
	cancel_delayed_work_sync(&chg->work);
	pm8150b_fast_charge_dpdm_set(chg, false);
	pm8150b_fast_charge_rt9759_set_enable(chg, false);
	if (chg->scp_active) {
		if (pm8150b_fast_charge_scp_restore_default(chg))
			chg->buck_blocked = true;
	}
	chg->scp_active = false;
	WRITE_ONCE(chg->scp_active, false);
	if (chg->fcp_active) {
		chg->fcp_active = false;
		if (pm8150b_fast_charge_fcp_restore_5v(chg))
			chg->buck_blocked = true;
	}
	if (!chg->buck_blocked) {
		regmap_write(chg->regmap, SMB5_USBIN_ADAPTER_ALLOW_OVERRIDE,
			     SMB5_ALLOW_DEFAULT);
		regmap_update_bits(chg->regmap, SMB5_CMD_ICL_OVERRIDE,
				   SMB5_ICL_OVERRIDE_BIT, 0);
		regmap_write(chg->regmap, SMB5_USBIN_ICL_OPTIONS,
			     SMB5_USBIN_ICL_OPTIONS_DEFAULT);
		regmap_write(chg->regmap, SMB5_USBIN_CURRENT_LIMIT_CFG,
			     SMB5_ICL_DEFAULT_MA / SMB5_ICL_STEP_MA);
		pm8150b_fast_charge_smb_set_hiz(chg, false);
	}
	if (chg->battery_psy) {
		power_supply_put(chg->battery_psy);
		chg->battery_psy = NULL;
	}
	if (chg->usb_psy) {
		power_supply_put(chg->usb_psy);
		chg->usb_psy = NULL;
	}
	dev_info(chg->dev, "DBY-W09 超级充电管理已卸载\n");
}

static const struct of_device_id pm8150b_fast_charge_of_match[] = {
	{ .compatible = "strayloaf,supercharge" },
	{ }
};
MODULE_DEVICE_TABLE(of, pm8150b_fast_charge_of_match);

static struct platform_driver pm8150b_fast_charge_driver = {
	.probe = pm8150b_fast_charge_probe,
	.remove = pm8150b_fast_charge_remove,
	.driver = {
		.name = "pm8150b-fast-charge",
		.of_match_table = pm8150b_fast_charge_of_match,
	},
};
module_platform_driver(pm8150b_fast_charge_driver);

MODULE_DESCRIPTION("DBY-W09 USB input, ACCP and direct charge manager");
MODULE_LICENSE("GPL");
