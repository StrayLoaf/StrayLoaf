// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek MT5727 wireless power transmitter.
 *
 * The Huawei MatePad 11 (DBY-W09) carries an MT5727 used as a small
 * wireless power transmitter.  A single power stage feeds two coils
 * through an analog switch: one coil charges the magnetic keyboard, the
 * other one the M-Pencil.  The accessories talk Bluetooth for data, so
 * this driver only has to keep the selected receiver side powered.
 *
 * Coil selection follows the vendor driver: each hall approach switches
 * to that accessory's coil, and the last approaching side wins when both
 * accessories stay attached.
 *
 * The chip runs the Qi transmitter state machine in its own firmware.
 * The driver configures the power limits, ping parameters and FOD
 * thresholds, starts and stops the transmitter, and answers the Huawei
 * proprietary FSK messages the receiver needs for the handshake.
 *
 * Register layout and programming sequence are taken from Huawei's
 * GPL-2.0 mt5727 driver
 * (drivers/hwpower/cc_hardware_ic/wireless_charge_ic/mt5727).
 */

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kobject.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#define MT5727_HW_CHIP_ID		0x5728
#define MT5727_CHIP_ID			0x5727

#define MT5727_REG_CHIP_INFO		0x0000
#define MT5727_CHIP_INFO_LEN		14

#define MT5727_REG_OP_MODE		0x0005
#define MT5727_OP_MODE_TX		BIT(2)
#define MT5727_REG_HW_CHIP_ID		0x5a50

#define MT5727_REG_TX_CMD		0x0008
#define MT5727_CMD_OVP			BIT(7)
#define MT5727_CMD_OCP			BIT(8)
#define MT5727_CMD_RST_SYS		BIT(4)
#define MT5727_CMD_SEND_MSG		BIT(6)
#define MT5727_CMD_START_TX		BIT(12)
#define MT5727_CMD_STOP_TX		BIT(13)

#define MT5727_REG_TX_IRQ_EN		0x0010
#define MT5727_REG_TX_IRQ		0x0014
#define MT5727_REG_TX_IRQ_CLR		0x0018
#define MT5727_REG_TX_IRQ_CLR_CTRL	0x0070

#define MT5727_IRQ_SS_PKT		BIT(0)
#define MT5727_IRQ_ID_PKT		BIT(1)
#define MT5727_IRQ_CFG_PKT		BIT(2)
#define MT5727_IRQ_DETECT_RX		BIT(3)
#define MT5727_IRQ_OCP			BIT(4)
#define MT5727_IRQ_FOD			BIT(5)
#define MT5727_IRQ_REMOVE_POWER		BIT(6)
#define MT5727_IRQ_POWER_TRANS		BIT(8)
#define MT5727_IRQ_OVP			BIT(10)
#define MT5727_IRQ_PP_PKT		BIT(11)
#define MT5727_IRQ_EPT_PKT		BIT(15)
#define MT5727_IRQ_CEP_TIMEOUT		BIT(18)
#define MT5727_IRQ_PING_OCP		BIT(22)
#define MT5727_IRQ_PING_OVP		BIT(23)

#define MT5727_REG_RX_PKT		0x0020
#define MT5727_RX_PKT_LEN		6
#define MT5727_REG_TX_MSG_HDR		0x0036
#define MT5727_REG_TX_MSG_CMD		0x0037
#define MT5727_REG_TX_MSG_DATA		0x0038

#define MT5727_REG_TX_MAX_FOP		0x004c
#define MT5727_REG_TX_MIN_FOP		0x004e
#define MT5727_REG_TX_PING_FREQ		0x0050
#define MT5727_REG_TX_PING_OCP		0x0052
#define MT5727_REG_TX_OCP		0x0054
#define MT5727_REG_TX_OVP		0x0058
#define MT5727_REG_TX_PLOSS_CNT		0x006c
#define MT5727_REG_TX_OP_FREQ		0x006e
#define MT5727_REG_TX_VRECT		0x008a
#define MT5727_REG_TX_IIN		0x008e
#define MT5727_REG_TX_VIN		0x0090
#define MT5727_REG_TX_PLOSS_TH0		0x0094
#define MT5727_REG_TX_PING_INTERVAL	0x00a6
#define MT5727_REG_TX_FSK_DEPTH		0x00a9
#define MT5727_REG_TX_EPT_SRC		0x00b0

#define MT5727_TX_OCP_MA		2000
#define MT5727_TX_OVP_MV		20000
#define MT5727_TX_PING_OCP_MA		900
#define MT5727_TX_FOD_TH		2700
#define MT5727_TX_FOD_CNT		3
#define MT5727_TX_PING_FREQ_KHZ		130
#define MT5727_TX_PING_INTERVAL_MS	120
#define MT5727_TX_MIN_FOP_KHZ		120
#define MT5727_TX_MAX_FOP_KHZ		145
#define MT5727_TX_FSK_DEPTH_VAL		130
#define MT5727_TX_IRQ_EN_VAL		0x00ceefff

#define MT5727_OSCF2P(f)		(80000 / (f) - 2)
#define MT5727_OSCP2F(p)		(80000 / (p) + 2)

#define MT5727_EPT_CEP_TIMEOUT		BIT(8)
#define MT5727_EPT_LVP			BIT(12)
#define MT5727_EPT_OTP			BIT(14)
#define MT5727_EPT_LCP			BIT(15)
#define MT5727_EPT_CFG			BIT(16)
#define MT5727_EPT_PING_OVP		BIT(17)

#define MT5727_ASK_HDR_1BYTE		0x18
#define MT5727_ASK_HDR_2BYTE		0x28
#define MT5727_ASK_HDR_3BYTE		0x38
#define MT5727_ASK_HDR_5BYTE		0x58
#define MT5727_CMD_ACK			0xff
#define MT5727_CMD_ACK_HEADER		0x1e
#define MT5727_CMD_GET_TX_VERSION	0x05
#define MT5727_CMD_SET_TX_VIN		0x0a
#define MT5727_CMD_RX_EVT		0x1a
#define MT5727_CMD_GET_TX_ID		0x3b
#define MT5727_CMD_GET_TX_CAP		0x41
#define MT5727_CMD_CHRG_STATE		0x43
#define MT5727_CMD_RX_PMAX		0x55
#define MT5727_CMD_BT_MAC1		0x52
#define MT5727_CMD_BT_MAC2		0x53
#define MT5727_CMD_BT_MODEL		0x54
#define MT5727_HANDSHAKE_ID		0x8866
#define MT5727_CHRG_STATE_DONE		BIT(1)

#define MT5727_I2C_RETRIES		3
#define MT5727_MONITOR_MS		2000
#define MT5727_PING_TIMEOUT_MS		30000
#define MT5727_PING_RETRY_MS		7000
#define MT5727_RESET_WAIT_MS		150

enum mt5727_coil {
	MT5727_COIL_PEN,
	MT5727_COIL_KEYBOARD,
};

struct mt5727 {
	struct i2c_client *client;
	struct mutex lock;
	struct gpio_desc *gpio_enable;
	struct gpio_desc *gpio_boost;
	struct gpio_desc *gpio_pen_en;
	struct gpio_desc *gpio_kb_en;
	struct gpio_desc *gpio_hall_kb;
	struct gpio_desc *gpio_hall_pen;
	struct gpio_desc *gpio_int;
	struct input_dev *input;
	bool tablet_mode;
	int irq;
	int hall_kb_irq;
	int hall_pen_irq;
	bool irq_enabled;

	struct work_struct irq_work;
	struct delayed_work hall_work;
	struct delayed_work monitor_work;

	bool powered;
	bool tx_on;
	bool auto_enabled;
	bool handshake_done;
	bool rx_present;
	bool vin_reported;

	enum mt5727_coil coil;
	bool pen_online;
	bool kb_online;
	unsigned long start_jiffies;
	bool retried;
	int mode_errors;

	u16 chip_id;
	u16 hw_id;
	u16 fw_major;
	u16 fw_minor;
	u16 vin;
	u16 iin;
	u16 vrect;
	u16 fop_period;
	u8 mode;
	u32 ept;

	u16 ping_freq_khz;
	u16 ping_interval_ms;
	u16 ping_ocp_ma;
	u16 min_fop_khz;
	u16 max_fop_khz;
	u16 fod_th;
	u16 fod_cnt;
};

static int mt5727_read_block(struct mt5727 *mt, u16 reg, u8 *buf, u16 len)
{
	struct i2c_client *client = mt->client;
	u8 addr[2] = { reg >> 8, reg & 0xff };
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = sizeof(addr),
			.buf = addr,
		}, {
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	int ret;
	int i;

	for (i = 0; i < MT5727_I2C_RETRIES; i++) {
		ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
		if (ret == ARRAY_SIZE(msgs))
			return 0;
		usleep_range(10000, 12000);
	}

	return ret < 0 ? ret : -EIO;
}

static int mt5727_write_block(struct mt5727 *mt, u16 reg,
			      const u8 *data, u16 len)
{
	struct i2c_client *client = mt->client;
	u8 buf[2 + 128];
	int ret;
	int i;

	if (len > 128)
		return -EINVAL;

	buf[0] = reg >> 8;
	buf[1] = reg & 0xff;
	memcpy(&buf[2], data, len);

	for (i = 0; i < MT5727_I2C_RETRIES; i++) {
		ret = i2c_master_send(client, buf, len + 2);
		if (ret == len + 2)
			return 0;
		usleep_range(10000, 12000);
	}

	return ret < 0 ? ret : -EIO;
}

static int mt5727_write_byte(struct mt5727 *mt, u16 reg, u8 val)
{
	return mt5727_write_block(mt, reg, &val, 1);
}

static int mt5727_read_word(struct mt5727 *mt, u16 reg, u16 *val)
{
	u8 buf[2];
	int ret;

	ret = mt5727_read_block(mt, reg, buf, sizeof(buf));
	if (ret)
		return ret;

	*val = buf[0] | (buf[1] << 8);
	return 0;
}

static int mt5727_write_word(struct mt5727 *mt, u16 reg, u16 val)
{
	u8 buf[2] = { val & 0xff, val >> 8 };

	return mt5727_write_block(mt, reg, buf, sizeof(buf));
}

static int mt5727_read_dword(struct mt5727 *mt, u16 reg, u32 *val)
{
	u8 buf[4];
	int ret;

	ret = mt5727_read_block(mt, reg, buf, sizeof(buf));
	if (ret)
		return ret;

	*val = buf[0] | (buf[1] << 8) | (buf[2] << 16) |
	       ((u32)buf[3] << 24);
	return 0;
}

static int mt5727_write_dword(struct mt5727 *mt, u16 reg, u32 val)
{
	u8 buf[4] = { val & 0xff, val >> 8, val >> 16, val >> 24 };

	return mt5727_write_block(mt, reg, buf, sizeof(buf));
}

static int mt5727_write_dword_mask(struct mt5727 *mt, u16 reg, u32 mask,
				   u32 shift, u32 val)
{
	u32 old;
	int ret;

	ret = mt5727_read_dword(mt, reg, &old);
	if (ret)
		return ret;

	old &= ~mask;
	old |= (val << shift) & mask;

	return mt5727_write_dword(mt, reg, old);
}

static int mt5727_power_on(struct mt5727 *mt)
{
	if (mt->powered)
		return 0;

	gpiod_set_value_cansleep(mt->gpio_boost, 1);
	usleep_range(20000, 22000);
	gpiod_set_value_cansleep(mt->gpio_enable, 1);
	usleep_range(20000, 22000);

	mt->powered = true;
	return 0;
}

static void mt5727_power_off(struct mt5727 *mt)
{
	if (!mt->powered)
		return;

	gpiod_set_value_cansleep(mt->gpio_enable, 0);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(mt->gpio_boost, 0);
	mt->powered = false;
}

static void mt5727_select_coil(struct mt5727 *mt, enum mt5727_coil coil)
{
	if (coil == MT5727_COIL_PEN) {
		gpiod_set_value_cansleep(mt->gpio_kb_en, 0);
		gpiod_set_value_cansleep(mt->gpio_pen_en, 1);
	} else {
		gpiod_set_value_cansleep(mt->gpio_pen_en, 0);
		gpiod_set_value_cansleep(mt->gpio_kb_en, 1);
	}
	usleep_range(1000, 2000);
	mt->coil = coil;
}

static int mt5727_chip_reset(struct mt5727 *mt)
{
	int ret;

	ret = mt5727_write_dword_mask(mt, MT5727_REG_TX_CMD,
				      MT5727_CMD_RST_SYS, 4, 1);
	if (ret)
		return ret;

	msleep(MT5727_RESET_WAIT_MS);
	return 0;
}

static int mt5727_chip_info(struct mt5727 *mt)
{
	u8 info[MT5727_CHIP_INFO_LEN];
	int ret;

	ret = mt5727_read_block(mt, MT5727_REG_CHIP_INFO, info, sizeof(info));
	if (ret)
		return ret;

	mt->chip_id = info[0] | (info[1] << 8);
	mt->fw_minor = info[4] | (info[5] << 8);
	mt->fw_major = info[6] | (info[7] << 8);
	return 0;
}

static int mt5727_chip_init(struct mt5727 *mt)
{
	int ret;

	ret = mt5727_write_word(mt, MT5727_REG_TX_OVP, MT5727_TX_OVP_MV);
	if (ret)
		return ret;
	ret = mt5727_write_dword_mask(mt, MT5727_REG_TX_CMD,
				      MT5727_CMD_OVP, 7, 1);
	if (ret)
		return ret;
	ret = mt5727_write_word(mt, MT5727_REG_TX_OCP, MT5727_TX_OCP_MA);
	if (ret)
		return ret;
	ret = mt5727_write_word(mt, MT5727_REG_TX_PING_OCP,
				mt->ping_ocp_ma);
	if (ret)
		return ret;
	ret = mt5727_write_dword_mask(mt, MT5727_REG_TX_CMD,
				      MT5727_CMD_OCP, 8, 1);
	if (ret)
		return ret;
	ret = mt5727_write_word(mt, MT5727_REG_TX_PLOSS_TH0, mt->fod_th);
	if (ret)
		return ret;
	ret = mt5727_write_word(mt, MT5727_REG_TX_PLOSS_CNT, mt->fod_cnt);
	if (ret)
		return ret;
	ret = mt5727_write_word(mt, MT5727_REG_TX_PING_FREQ,
				MT5727_OSCF2P(mt->ping_freq_khz));
	if (ret)
		return ret;
	ret = mt5727_write_word(mt, MT5727_REG_TX_MIN_FOP,
				MT5727_OSCF2P(mt->min_fop_khz));
	if (ret)
		return ret;
	ret = mt5727_write_word(mt, MT5727_REG_TX_MAX_FOP,
				MT5727_OSCF2P(mt->max_fop_khz));
	if (ret)
		return ret;
	ret = mt5727_write_word(mt, MT5727_REG_TX_PING_INTERVAL,
				mt->ping_interval_ms);
	if (ret)
		return ret;
	ret = mt5727_write_dword(mt, MT5727_REG_TX_IRQ_EN,
				 MT5727_TX_IRQ_EN_VAL);
	if (ret)
		dev_err(&mt->client->dev, "chip init failed: %d\n", ret);

	return ret;
}

static int mt5727_set_tx_mode(struct mt5727 *mt, bool enable)
{
	int ret;

	if (enable) {
		ret = mt5727_write_dword_mask(mt, MT5727_REG_TX_CMD,
					      MT5727_CMD_START_TX, 12, 1);
		if (ret)
			return ret;
		return mt5727_write_word(mt, MT5727_REG_TX_FSK_DEPTH,
					 MT5727_TX_FSK_DEPTH_VAL);
	}

	return mt5727_write_dword_mask(mt, MT5727_REG_TX_CMD,
				       MT5727_CMD_STOP_TX, 13, 1);
}

static int mt5727_clear_interrupt(struct mt5727 *mt, u32 intr)
{
	int ret;

	ret = mt5727_write_dword(mt, MT5727_REG_TX_IRQ_CLR, intr);
	if (ret)
		return ret;

	return mt5727_write_byte(mt, MT5727_REG_TX_IRQ_CLR_CTRL, 1);
}

static int mt5727_send_fsk(struct mt5727 *mt, u8 cmd,
			   const u8 *data, int len)
{
	u8 header;
	int ret;

	if (len > 4)
		return -EINVAL;

	header = (cmd == MT5727_CMD_ACK) ? MT5727_CMD_ACK_HEADER :
		 (0x0f | ((len + 1) << 4));

	ret = mt5727_write_byte(mt, MT5727_REG_TX_MSG_HDR, header);
	if (ret)
		return ret;
	ret = mt5727_write_byte(mt, MT5727_REG_TX_MSG_CMD, cmd);
	if (ret)
		return ret;

	if (len) {
		ret = mt5727_write_block(mt, MT5727_REG_TX_MSG_DATA,
					 data, len);
		if (ret)
			return ret;
	}

	return mt5727_write_dword_mask(mt, MT5727_REG_TX_CMD,
				       MT5727_CMD_SEND_MSG, 6, 1);
}

static void mt5727_stop_locked(struct mt5727 *mt);

static void mt5727_handle_ask_packet(struct mt5727 *mt)
{
	struct device *dev = &mt->client->dev;
	u8 pkt[MT5727_RX_PKT_LEN];
	u8 fw[4];
	u16 tx_id;
	int ret;

	ret = mt5727_read_block(mt, MT5727_REG_RX_PKT, pkt, sizeof(pkt));
	if (ret) {
		dev_err_ratelimited(dev, "cannot read RX packet\n");
		return;
	}

	mt->rx_present = true;
	dev_dbg(dev, "RX packet %*ph\n", (int)sizeof(pkt), pkt);

	switch (pkt[0]) {
	case MT5727_ASK_HDR_1BYTE:
		switch (pkt[1]) {
		case MT5727_CMD_GET_TX_VERSION:
			fw[0] = mt->fw_major & 0xff;
			fw[1] = mt->fw_major >> 8;
			fw[2] = mt->fw_minor & 0xff;
			fw[3] = mt->fw_minor >> 8;
			ret = mt5727_send_fsk(mt, pkt[1], fw, sizeof(fw));
			if (ret)
				dev_err_ratelimited(dev,
						    "version reply failed: %d\n",
						    ret);
			break;
		default:
			goto unhandled;
		}
		break;

	case MT5727_ASK_HDR_2BYTE:
		switch (pkt[1]) {
		case MT5727_CMD_RX_EVT:
		case MT5727_CMD_RX_PMAX:
			ret = mt5727_send_fsk(mt, MT5727_CMD_ACK, NULL, 0);
			if (ret)
				dev_err_ratelimited(dev, "ACK failed: %d\n", ret);
			break;
		case MT5727_CMD_CHRG_STATE:
			ret = mt5727_send_fsk(mt, MT5727_CMD_ACK, NULL, 0);
			if (ret)
				dev_err_ratelimited(dev, "ACK failed: %d\n", ret);
			if (pkt[2] & MT5727_CHRG_STATE_DONE) {
				dev_info(dev, "receiver reports charge complete\n");
				mt5727_stop_locked(mt);
			}
			break;
		default:
			goto unhandled;
		}
		break;

	case MT5727_ASK_HDR_3BYTE:
		switch (pkt[1]) {
		case MT5727_CMD_GET_TX_ID:
			tx_id = pkt[2] << 8 | pkt[3];
			if (tx_id != MT5727_HANDSHAKE_ID)
				break;
			ret = mt5727_send_fsk(mt, pkt[1], &pkt[2], 2);
			if (ret) {
				dev_err(dev, "handshake reply failed: %d\n", ret);
				break;
			}
			mt->handshake_done = true;
			dev_info(dev, "wireless accessory handshake done\n");
			break;
		case MT5727_CMD_SET_TX_VIN:
			ret = mt5727_send_fsk(mt, MT5727_CMD_ACK, NULL, 0);
			if (ret)
				dev_err_ratelimited(dev, "ACK failed: %d\n", ret);
			break;
		default:
			goto unhandled;
		}
		break;

	case MT5727_ASK_HDR_5BYTE:
		switch (pkt[1]) {
		case MT5727_CMD_BT_MAC1:
		case MT5727_CMD_BT_MAC2:
		case MT5727_CMD_BT_MODEL:
			ret = mt5727_send_fsk(mt, MT5727_CMD_ACK, NULL, 0);
			if (ret)
				dev_err_ratelimited(dev, "ACK failed: %d\n", ret);
			break;
		default:
			goto unhandled;
		}
		break;

	default:
unhandled:
		dev_info_ratelimited(dev, "unhandled RX packet %*ph\n",
				     (int)sizeof(pkt), pkt);
		break;
	}
}

static void mt5727_handle_ept(struct mt5727 *mt)
{
	struct device *dev = &mt->client->dev;
	u32 ept;
	int ret;

	ret = mt5727_read_dword(mt, MT5727_REG_TX_EPT_SRC, &ept);
	if (ret) {
		dev_err_ratelimited(dev, "cannot read EPT source\n");
		return;
	}

	mt->ept = ept;
	(void)mt5727_write_dword(mt, MT5727_REG_TX_EPT_SRC, 0);

	if (ept & MT5727_EPT_CEP_TIMEOUT)
		mt->rx_present = false;

	if (ept & (MT5727_EPT_LVP | MT5727_EPT_OTP | MT5727_EPT_LCP |
		   MT5727_EPT_PING_OVP)) {
		dev_warn(dev, "transmitter fault 0x%08x, stop\n", ept);
		mt5727_stop_locked(mt);
	}
}

static void mt5727_handle_irq(struct mt5727 *mt, u32 intr)
{
	struct device *dev = &mt->client->dev;

	(void)mt5727_clear_interrupt(mt, intr);

	if (intr & (MT5727_IRQ_SS_PKT | MT5727_IRQ_ID_PKT |
		    MT5727_IRQ_CFG_PKT | MT5727_IRQ_PP_PKT))
		mt5727_handle_ask_packet(mt);

	if (intr & (MT5727_IRQ_DETECT_RX | MT5727_IRQ_POWER_TRANS))
		mt->rx_present = true;

	if (intr & MT5727_IRQ_EPT_PKT)
		mt5727_handle_ept(mt);

	if (intr & MT5727_IRQ_REMOVE_POWER)
		mt->rx_present = false;

	if (intr & MT5727_IRQ_CEP_TIMEOUT) {
		mt->rx_present = false;
		dev_info(dev, "receiver stopped responding\n");
	}

	if (intr & (MT5727_IRQ_OCP | MT5727_IRQ_OVP)) {
		dev_warn(dev, "transmitter fault, status 0x%08x\n", intr);
		mt5727_stop_locked(mt);
	}

	if (intr & MT5727_IRQ_FOD)
		dev_warn_ratelimited(dev, "foreign object detected\n");

	if (intr & (MT5727_IRQ_PING_OCP | MT5727_IRQ_PING_OVP))
		dev_warn_ratelimited(dev, "ping fault, status 0x%08x\n", intr);
}

static void mt5727_irq_work(struct work_struct *work)
{
	struct mt5727 *mt = container_of(work, struct mt5727, irq_work);
	u32 intr;
	int ret;

	mutex_lock(&mt->lock);

	if (!mt->tx_on)
		goto out;

	ret = mt5727_read_dword(mt, MT5727_REG_TX_IRQ, &intr);
	if (!ret)
		mt5727_handle_irq(mt, intr);

	if (mt->tx_on && !gpiod_get_raw_value_cansleep(mt->gpio_int)) {
		ret = mt5727_read_dword(mt, MT5727_REG_TX_IRQ, &intr);
		if (!ret && intr)
			mt5727_handle_irq(mt, intr);
		else
			(void)mt5727_clear_interrupt(mt, 0xffffffff);
	}

out:
	if (mt->tx_on && !mt->irq_enabled) {
		enable_irq(mt->irq);
		mt->irq_enabled = true;
	}
	mutex_unlock(&mt->lock);
}

static irqreturn_t mt5727_interrupt(int irq, void *data)
{
	struct mt5727 *mt = data;

	if (mt->irq_enabled) {
		disable_irq_nosync(irq);
		mt->irq_enabled = false;
		schedule_work(&mt->irq_work);
	}

	return IRQ_HANDLED;
}

static int mt5727_start_locked(struct mt5727 *mt, enum mt5727_coil coil)
{
	struct device *dev = &mt->client->dev;
	int ret;

	if (mt->tx_on)
		mt5727_stop_locked(mt);

	mt5727_select_coil(mt, coil);

	ret = mt5727_power_on(mt);
	if (ret)
		return ret;

	ret = mt5727_chip_init(mt);
	if (ret)
		goto err_power;

	ret = mt5727_set_tx_mode(mt, true);
	if (ret)
		goto err_power;

	mt->tx_on = true;
	mt->rx_present = false;
	mt->handshake_done = false;
	mt->vin_reported = false;
	mt->retried = false;
	mt->mode_errors = 0;
	mt->start_jiffies = jiffies;

	if (!mt->irq_enabled) {
		enable_irq(mt->irq);
		mt->irq_enabled = true;
	}
	mod_delayed_work(system_dfl_wq, &mt->monitor_work,
			 msecs_to_jiffies(1000));

	dev_info(dev, "transmitter started on %s coil\n",
		 coil == MT5727_COIL_PEN ? "pen" : "keyboard");
	return 0;

err_power:
	mt5727_power_off(mt);
	return ret;
}

static void mt5727_stop_locked(struct mt5727 *mt)
{
	if (mt->irq_enabled) {
		disable_irq_nosync(mt->irq);
		mt->irq_enabled = false;
	}

	if (mt->tx_on) {
		(void)mt5727_set_tx_mode(mt, false);
		mt->tx_on = false;
		mt->rx_present = false;
		mt->handshake_done = false;
		dev_info(&mt->client->dev, "transmitter stopped\n");
	}

	mt5727_power_off(mt);
}

static void mt5727_monitor_work(struct work_struct *work)
{
	struct mt5727 *mt = container_of(work, struct mt5727,
					 monitor_work.work);
	struct device *dev = &mt->client->dev;
	unsigned long timeout;
	u32 intr;
	u16 mode;
	int ret;

	mutex_lock(&mt->lock);

	if (!mt->tx_on)
		goto out;

	ret = mt5727_read_word(mt, MT5727_REG_OP_MODE, &mode);
	if (!ret) {
		mt->mode = mode;
		if (!(mode & MT5727_OP_MODE_TX)) {
			if (++mt->mode_errors >= 3) {
				dev_warn(dev, "chip left TX mode, reinitializing\n");
				if (!mt5727_chip_init(mt))
					(void)mt5727_set_tx_mode(mt, true);
				mt->mode_errors = 0;
			}
		} else {
			mt->mode_errors = 0;
		}
	}

	ret = mt5727_read_dword(mt, MT5727_REG_TX_IRQ, &intr);
	if (!ret && intr)
		mt5727_handle_irq(mt, intr);

	if (!mt->tx_on)
		goto out;

	(void)mt5727_read_word(mt, MT5727_REG_TX_IIN, &mt->iin);
	(void)mt5727_read_word(mt, MT5727_REG_TX_VIN, &mt->vin);
	(void)mt5727_read_word(mt, MT5727_REG_TX_VRECT, &mt->vrect);
	(void)mt5727_read_word(mt, MT5727_REG_TX_OP_FREQ, &mt->fop_period);

	if (!mt->vin_reported) {
		dev_info(dev, "transmitter VIN %u mV\n", mt->vin);
		mt->vin_reported = true;
	}

	timeout = mt->retried ? MT5727_PING_RETRY_MS : MT5727_PING_TIMEOUT_MS;
	if (!mt->rx_present &&
	    time_after(jiffies, mt->start_jiffies + msecs_to_jiffies(timeout))) {
		if (!mt->retried) {
			dev_info(dev, "no receiver response, resetting transmitter\n");
			if (!mt5727_chip_reset(mt) && !mt5727_chip_init(mt))
				(void)mt5727_set_tx_mode(mt, true);
			mt->retried = true;
			mt->start_jiffies = jiffies;
		} else {
			dev_warn(dev, "no receiver response, stopping transmitter\n");
			mt5727_stop_locked(mt);
		}
	}

out:
	if (mt->tx_on)
		mod_delayed_work(system_dfl_wq, &mt->monitor_work,
				 msecs_to_jiffies(MT5727_MONITOR_MS));
	mutex_unlock(&mt->lock);
}

static void mt5727_notify_accessory(struct mt5727 *mt, enum mt5727_coil coil)
{
	char *envp[] = {
		"MT5727_EVENT=accessory_present",
		coil == MT5727_COIL_KEYBOARD ? "MT5727_COIL=keyboard"
					     : "MT5727_COIL=pen",
		NULL,
	};

	kobject_uevent_env(&mt->client->dev.kobj, KOBJ_CHANGE, envp);
}

static void mt5727_report_tablet_mode(struct mt5727 *mt, bool attached)
{
	bool tablet = !attached;

	if (!mt->input || tablet == mt->tablet_mode)
		return;

	mt->tablet_mode = tablet;
	input_report_switch(mt->input, SW_TABLET_MODE, tablet);
	input_sync(mt->input);
}

static void mt5727_hall_work(struct work_struct *work)
{
	struct mt5727 *mt = container_of(work, struct mt5727, hall_work.work);
	enum mt5727_coil coil = mt->coil;
	bool notify = false;
	bool kb;
	bool pen;

	mutex_lock(&mt->lock);

	kb = mt->gpio_hall_kb &&
	     gpiod_get_value_cansleep(mt->gpio_hall_kb) > 0;
	pen = mt->gpio_hall_pen &&
	      gpiod_get_value_cansleep(mt->gpio_hall_pen) > 0;

	mt5727_report_tablet_mode(mt, kb);

	if (!mt->auto_enabled)
		goto out;

	if (pen != mt->pen_online) {
		if (pen) {
			int ret;

			mt->pen_online = true;
			coil = MT5727_COIL_PEN;
			if (!mt->tx_on || mt->coil != coil) {
				dev_info(&mt->client->dev,
					 "pen hall active\n");
				ret = mt5727_start_locked(mt, coil);
				if (ret)
					dev_err(&mt->client->dev,
						"cannot start transmitter: %d\n",
						ret);
				else
					notify = true;
			}
		} else {
			if (!(mt->pen_online && mt->kb_online) && mt->tx_on)
				mt5727_stop_locked(mt);
			mt->pen_online = false;
		}
	}

	if (kb != mt->kb_online) {
		if (kb) {
			int ret;

			mt->kb_online = true;
			coil = MT5727_COIL_KEYBOARD;
			if (!mt->tx_on || mt->coil != coil) {
				dev_info(&mt->client->dev,
					 "keyboard hall active\n");
				ret = mt5727_start_locked(mt, coil);
				if (ret)
					dev_err(&mt->client->dev,
						"cannot start transmitter: %d\n",
						ret);
				else
					notify = true;
			}
		} else {
			if (!(mt->pen_online && mt->kb_online) && mt->tx_on)
				mt5727_stop_locked(mt);
			mt->kb_online = false;
		}
	}

out:
	mutex_unlock(&mt->lock);

	if (notify)
		mt5727_notify_accessory(mt, coil);
}

static ssize_t tx_enable_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct mt5727 *mt = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", mt->tx_on);
}

static ssize_t tx_enable_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct mt5727 *mt = dev_get_drvdata(dev);
	bool enable;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;

	mutex_lock(&mt->lock);
	if (enable)
		ret = mt5727_start_locked(mt, mt->coil);
	else
		mt5727_stop_locked(mt);
	mutex_unlock(&mt->lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(tx_enable);

static ssize_t tx_coil_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct mt5727 *mt = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n",
			  mt->coil == MT5727_COIL_PEN ? "pen" : "keyboard");
}

static ssize_t tx_coil_store(struct device *dev,
			     struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct mt5727 *mt = dev_get_drvdata(dev);
	enum mt5727_coil coil;
	int ret = 0;

	if (sysfs_streq(buf, "pen"))
		coil = MT5727_COIL_PEN;
	else if (sysfs_streq(buf, "keyboard"))
		coil = MT5727_COIL_KEYBOARD;
	else
		return -EINVAL;

	mutex_lock(&mt->lock);
	if (mt->tx_on && mt->coil != coil) {
		mt5727_stop_locked(mt);
		ret = mt5727_start_locked(mt, coil);
	} else {
		mt->coil = coil;
	}
	mutex_unlock(&mt->lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(tx_coil);

static ssize_t tx_auto_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct mt5727 *mt = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", mt->auto_enabled);
}

static ssize_t tx_auto_store(struct device *dev,
			     struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct mt5727 *mt = dev_get_drvdata(dev);
	bool enable;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;

	mutex_lock(&mt->lock);
	mt->auto_enabled = enable;
	if (enable)
		mod_delayed_work(system_dfl_wq, &mt->hall_work,
				 msecs_to_jiffies(0));
	mutex_unlock(&mt->lock);

	return count;
}
static DEVICE_ATTR_RW(tx_auto);

static ssize_t tx_status_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct mt5727 *mt = dev_get_drvdata(dev);
	int kb = 0;
	int pen = 0;
	int len = 0;

	mutex_lock(&mt->lock);
	if (mt->gpio_hall_kb)
		kb = gpiod_get_value_cansleep(mt->gpio_hall_kb);
	if (mt->gpio_hall_pen)
		pen = gpiod_get_value_cansleep(mt->gpio_hall_pen);
	len += sysfs_emit_at(buf, len, "powered: %d\n", mt->powered);
	len += sysfs_emit_at(buf, len, "tx_on: %d\n", mt->tx_on);
	len += sysfs_emit_at(buf, len, "hall_keyboard: %d\n", kb > 0);
	len += sysfs_emit_at(buf, len, "hall_pen: %d\n", pen > 0);
	len += sysfs_emit_at(buf, len, "coil: %s\n",
			     mt->coil == MT5727_COIL_PEN ? "pen" : "keyboard");
	len += sysfs_emit_at(buf, len, "auto: %d\n", mt->auto_enabled);
	len += sysfs_emit_at(buf, len, "mode: 0x%02x\n", mt->mode);
	len += sysfs_emit_at(buf, len, "rx_present: %d\n", mt->rx_present);
	len += sysfs_emit_at(buf, len, "handshake: %d\n", mt->handshake_done);
	len += sysfs_emit_at(buf, len, "chip_id: 0x%04x\n", mt->chip_id);
	len += sysfs_emit_at(buf, len, "hw_id: 0x%04x\n", mt->hw_id);
	len += sysfs_emit_at(buf, len, "fw_major: %u\n", mt->fw_major);
	len += sysfs_emit_at(buf, len, "fw_minor: %u\n", mt->fw_minor);
	len += sysfs_emit_at(buf, len, "vin_mv: %u\n", mt->vin);
	len += sysfs_emit_at(buf, len, "iin_ma: %u\n", mt->iin);
	len += sysfs_emit_at(buf, len, "vrect_mv: %u\n", mt->vrect);
	len += sysfs_emit_at(buf, len, "fop_period: %u\n", mt->fop_period);
	len += sysfs_emit_at(buf, len, "ept: 0x%08x\n", mt->ept);
	mutex_unlock(&mt->lock);

	return len;
}
static DEVICE_ATTR_RO(tx_status);

static struct attribute *mt5727_attrs[] = {
	&dev_attr_tx_enable.attr,
	&dev_attr_tx_coil.attr,
	&dev_attr_tx_auto.attr,
	&dev_attr_tx_status.attr,
	NULL,
};

static const struct attribute_group mt5727_group = {
	.attrs = mt5727_attrs,
};

static int mt5727_prop_u16(struct device *dev, const char *name,
			   u16 *value, u32 min, u32 max)
{
	u32 val;
	int ret;

	ret = device_property_read_u32(dev, name, &val);
	if (ret)
		return 0;

	if (val < min || val > max) {
		dev_err(dev, "invalid %s: %u, expected %u..%u\n",
			name, val, min, max);
		return -EINVAL;
	}

	*value = val;
	return 0;
}

static int mt5727_parse_dt(struct mt5727 *mt)
{
	struct device *dev = &mt->client->dev;
	int ret;

	mt->ping_freq_khz = MT5727_TX_PING_FREQ_KHZ;
	ret = mt5727_prop_u16(dev, "mediatek,ping-freq-khz",
			      &mt->ping_freq_khz, 100, 150);
	if (ret)
		return ret;

	mt->ping_interval_ms = MT5727_TX_PING_INTERVAL_MS;
	ret = mt5727_prop_u16(dev, "mediatek,ping-interval-ms",
			      &mt->ping_interval_ms, 10, 1000);
	if (ret)
		return ret;

	mt->ping_ocp_ma = MT5727_TX_PING_OCP_MA;
	ret = mt5727_prop_u16(dev, "mediatek,ping-ocp-ma",
			      &mt->ping_ocp_ma, 100, 3000);
	if (ret)
		return ret;

	mt->min_fop_khz = MT5727_TX_MIN_FOP_KHZ;
	ret = mt5727_prop_u16(dev, "mediatek,min-fop-khz",
			      &mt->min_fop_khz, 113, 145);
	if (ret)
		return ret;

	mt->max_fop_khz = MT5727_TX_MAX_FOP_KHZ;
	ret = mt5727_prop_u16(dev, "mediatek,max-fop-khz",
			      &mt->max_fop_khz, mt->min_fop_khz, 145);
	if (ret)
		return ret;

	mt->fod_th = MT5727_TX_FOD_TH;
	ret = mt5727_prop_u16(dev, "mediatek,fod-threshold",
			      &mt->fod_th, 0, U16_MAX);
	if (ret)
		return ret;

	mt->fod_cnt = MT5727_TX_FOD_CNT;
	ret = mt5727_prop_u16(dev, "mediatek,fod-count",
			      &mt->fod_cnt, 0, 100);
	if (ret)
		return ret;

	return 0;
}

static int mt5727_request_gpios(struct mt5727 *mt)
{
	struct device *dev = &mt->client->dev;

	mt->gpio_enable = devm_gpiod_get(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(mt->gpio_enable))
		return dev_err_probe(dev, PTR_ERR(mt->gpio_enable),
				     "cannot get enable GPIO\n");

	mt->gpio_boost = devm_gpiod_get(dev, "boost", GPIOD_OUT_LOW);
	if (IS_ERR(mt->gpio_boost))
		return dev_err_probe(dev, PTR_ERR(mt->gpio_boost),
				     "cannot get boost GPIO\n");

	mt->gpio_pen_en = devm_gpiod_get(dev, "pen-en", GPIOD_OUT_LOW);
	if (IS_ERR(mt->gpio_pen_en))
		return dev_err_probe(dev, PTR_ERR(mt->gpio_pen_en),
				     "cannot get pen coil GPIO\n");

	mt->gpio_kb_en = devm_gpiod_get(dev, "keyboard-en", GPIOD_OUT_LOW);
	if (IS_ERR(mt->gpio_kb_en))
		return dev_err_probe(dev, PTR_ERR(mt->gpio_kb_en),
				     "cannot get keyboard coil GPIO\n");

	mt->gpio_int = devm_gpiod_get(dev, "int", GPIOD_IN);
	if (IS_ERR(mt->gpio_int))
		return dev_err_probe(dev, PTR_ERR(mt->gpio_int),
				     "cannot get interrupt GPIO\n");

	mt->gpio_hall_kb = devm_gpiod_get_optional(dev, "keyboard-hall",
						   GPIOD_IN);
	if (IS_ERR(mt->gpio_hall_kb))
		return dev_err_probe(dev, PTR_ERR(mt->gpio_hall_kb),
				     "cannot get keyboard hall GPIO\n");

	mt->gpio_hall_pen = devm_gpiod_get_optional(dev, "pen-hall", GPIOD_IN);
	if (IS_ERR(mt->gpio_hall_pen))
		return dev_err_probe(dev, PTR_ERR(mt->gpio_hall_pen),
				     "cannot get pen hall GPIO\n");

	return 0;
}

static irqreturn_t mt5727_hall_isr(int irq, void *data);

static int mt5727_request_hall_irq(struct mt5727 *mt,
				   struct gpio_desc *gpio, const char *name,
				   int *irq_out)
{
	struct device *dev = &mt->client->dev;
	int irq;
	int ret;

	if (!gpio)
		return 0;

	irq = gpiod_to_irq(gpio);
	if (irq < 0)
		return irq;

	ret = devm_request_irq(dev, irq, mt5727_hall_isr,
			       IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING,
			       name, mt);
	if (ret)
		return dev_err_probe(dev, ret, "cannot request %s IRQ\n", name);

	*irq_out = irq;
	return 0;
}

static irqreturn_t mt5727_hall_isr(int irq, void *data)
{
	struct mt5727 *mt = data;

	mod_delayed_work(system_dfl_wq, &mt->hall_work, msecs_to_jiffies(100));
	return IRQ_HANDLED;
}

static int mt5727_register_input(struct mt5727 *mt)
{
	struct device *dev = &mt->client->dev;
	int ret;

	if (!mt->gpio_hall_kb)
		return 0;

	mt->input = devm_input_allocate_device(dev);
	if (!mt->input)
		return dev_err_probe(dev, -ENOMEM,
				     "cannot allocate input device\n");

	mt->input->name = "MT5727 Tablet Mode";
	mt->input->phys = "mt5727/input0";
	mt->input->id.bustype = BUS_I2C;

	input_set_capability(mt->input, EV_SW, SW_TABLET_MODE);

	ret = input_register_device(mt->input);
	if (ret)
		return dev_err_probe(dev, ret, "cannot register input device\n");

	return 0;
}

static int mt5727_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct mt5727 *mt;
	u16 hw_id;
	int ret;

	mt = devm_kzalloc(dev, sizeof(*mt), GFP_KERNEL);
	if (!mt)
		return -ENOMEM;

	mt->client = client;
	mt->coil = MT5727_COIL_KEYBOARD;
	i2c_set_clientdata(client, mt);
	mutex_init(&mt->lock);
	INIT_WORK(&mt->irq_work, mt5727_irq_work);
	INIT_DELAYED_WORK(&mt->hall_work, mt5727_hall_work);
	INIT_DELAYED_WORK(&mt->monitor_work, mt5727_monitor_work);

	ret = mt5727_parse_dt(mt);
	if (ret)
		return ret;

	ret = mt5727_request_gpios(mt);
	if (ret)
		return ret;

	ret = mt5727_power_on(mt);
	if (ret)
		return ret;

	ret = mt5727_read_word(mt, MT5727_REG_HW_CHIP_ID, &hw_id);
	if (!ret)
		ret = mt5727_chip_info(mt);
	mt5727_power_off(mt);

	if (ret)
		return dev_err_probe(dev, ret, "cannot talk to the chip\n");

	if (hw_id != MT5727_HW_CHIP_ID && hw_id != MT5727_CHIP_ID)
		return dev_err_probe(dev, -ENODEV,
				     "unexpected chip ID 0x%04x\n", hw_id);

	mt->hw_id = hw_id;

	if (client->irq <= 0)
		return dev_err_probe(dev, -EINVAL,
				     "missing interrupt line\n");

	mt->irq = client->irq;
	ret = devm_request_irq(dev, mt->irq, mt5727_interrupt,
			       IRQF_TRIGGER_FALLING | IRQF_NO_AUTOEN,
			       "mt5727", mt);
	if (ret)
		return dev_err_probe(dev, ret, "cannot request IRQ\n");

	ret = mt5727_request_hall_irq(mt, mt->gpio_hall_kb,
				      "mt5727-keyboard-hall",
				      &mt->hall_kb_irq);
	if (ret)
		return ret;
	ret = mt5727_request_hall_irq(mt, mt->gpio_hall_pen,
				      "mt5727-pen-hall",
				      &mt->hall_pen_irq);
	if (ret)
		return ret;

	ret = mt5727_register_input(mt);
	if (ret)
		return ret;

	if (mt->input) {
		int kb = gpiod_get_value_cansleep(mt->gpio_hall_kb);

		if (kb >= 0)
			mt5727_report_tablet_mode(mt, kb > 0);
	}

	mt->auto_enabled = mt->gpio_hall_kb || mt->gpio_hall_pen;

	ret = devm_device_add_group(dev, &mt5727_group);
	if (ret)
		return ret;

	dev_info(dev,
		 "MT5727 ready, chip 0x%04x, fw %u.%u\n",
		 mt->chip_id, mt->fw_major, mt->fw_minor);

	if (mt->auto_enabled)
		mod_delayed_work(system_dfl_wq, &mt->hall_work,
				 msecs_to_jiffies(200));

	return 0;
}

static void mt5727_remove(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct mt5727 *mt = i2c_get_clientdata(client);

	device_remove_group(dev, &mt5727_group);

	mutex_lock(&mt->lock);
	mt->auto_enabled = false;
	mt5727_stop_locked(mt);
	mutex_unlock(&mt->lock);

	disable_irq(mt->irq);

	if (mt->hall_kb_irq > 0)
		disable_irq(mt->hall_kb_irq);
	if (mt->hall_pen_irq > 0)
		disable_irq(mt->hall_pen_irq);

	cancel_work_sync(&mt->irq_work);
	cancel_delayed_work_sync(&mt->hall_work);
	cancel_delayed_work_sync(&mt->monitor_work);
}

static const struct of_device_id mt5727_of_match[] = {
	{ .compatible = "mediatek,mt5727" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt5727_of_match);

static struct i2c_driver mt5727_driver = {
	.driver = {
		.name = "mt5727",
		.of_match_table = mt5727_of_match,
	},
	.probe = mt5727_probe,
	.remove = mt5727_remove,
};
module_i2c_driver(mt5727_driver);

MODULE_DESCRIPTION("MediaTek MT5727 wireless power transmitter");
MODULE_LICENSE("GPL");
