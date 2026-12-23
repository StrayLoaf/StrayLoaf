// SPDX-License-Identifier: GPL-2.0

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_wakeup.h>
#include <linux/printk.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "novatek-n9z.h"

static unsigned int dump_frames;
module_param(dump_frames, uint, 0644);
MODULE_PARM_DESC(dump_frames, "输出接下来 N 帧无效数据的分布统计");

static unsigned int dump_raw;
module_param(dump_raw, uint, 0644);
MODULE_PARM_DESC(dump_raw, "输出接下来 N 帧原始数据，包含无效帧");

static unsigned int frame_len = NVT_FRAME_LEN;
module_param(frame_len, uint, 0644);
MODULE_PARM_DESC(frame_len, "0x20 命令的读取字节数");

static unsigned int pen_sync_count;
module_param(pen_sync_count, uint, 0444);
MODULE_PARM_DESC(pen_sync_count, "累计识别为笔扫描帧的帧数");

static DEFINE_MUTEX(nvt_cmd_lock);
static struct nvt_data *nvt_cmd_ctx;

static void nvt_schedule_pen_cmd(void)
{
	struct nvt_data *ts;

	mutex_lock(&nvt_cmd_lock);
	ts = nvt_cmd_ctx;
	if (ts)
		schedule_delayed_work(&ts->pen_cmd_work, 0);
	mutex_unlock(&nvt_cmd_lock);
}

static int nvt_pen_uint_set(const char *val, const struct kernel_param *kp)
{
	unsigned int v;
	int ret;

	ret = kstrtouint(val, 0, &v);
	if (ret)
		return ret;

	WRITE_ONCE(*(unsigned int *)kp->arg, v);
	nvt_schedule_pen_cmd();
	return 0;
}

static const struct kernel_param_ops nvt_pen_uint_ops = {
	.set = nvt_pen_uint_set,
	.get = param_get_uint,
};

static unsigned int pen_status = 0xFF;
module_param_cb(pen_status, &nvt_pen_uint_ops, &pen_status, 0644);
MODULE_PARM_DESC(pen_status, "笔蓝牙状态：0 断开，1 连接，2 吸附，0xFF 未设置");

static unsigned int pen_enable;
module_param_cb(pen_enable, &nvt_pen_uint_ops, &pen_enable, 0644);
MODULE_PARM_DESC(pen_enable, "HPP3.0 主动笔协议：0 关闭，1 使能");

#define NVT_PEN_ID 6

static unsigned int pen_freq = 0xFFFF;
module_param(pen_freq, uint, 0444);
MODULE_PARM_DESC(pen_freq, "笔检测频点，0xFFFF 未设置");

static char pen_raw[32];
static struct kparam_string pen_raw_string = {
	.maxlen = sizeof(pen_raw),
	.string = pen_raw,
};

static void nvt_irq_disable(struct nvt_data *ts);
static void nvt_irq_enable(struct nvt_data *ts);

static int nvt_pen_raw_set(const char *val, const struct kernel_param *kp)
{
	struct nvt_data *ts;
	unsigned int cmd, sub, arg0, arg1;
	int ret;

	ret = sscanf(val, "%x %x %x %x", &cmd, &sub, &arg0, &arg1);
	if (ret != 4 || (cmd | sub | arg0 | arg1) > 0xff)
		return -EINVAL;

	strscpy(pen_raw, val, sizeof(pen_raw));

	mutex_lock(&nvt_cmd_lock);
	ts = nvt_cmd_ctx;
	if (!ts) {
		mutex_unlock(&nvt_cmd_lock);
		return -ENODEV;
	}

	mutex_lock(&ts->power_lock);
	if (!ts->panel_on || !ts->afe_ready) {
		ret = -EAGAIN;
	} else {
		nvt_irq_disable(ts);
		ret = nvt_send_fw_cmd(ts, cmd, sub, arg0, arg1);
		nvt_irq_enable(ts);
	}
	mutex_unlock(&ts->power_lock);

	dev_info(&ts->spi->dev, "pen raw %02x %02x %02x %02x: %d\n",
		 cmd, sub, arg0, arg1, ret);
	mutex_unlock(&nvt_cmd_lock);
	return ret;
}

static const struct kernel_param_ops nvt_pen_raw_ops = {
	.set = nvt_pen_raw_set,
	.get = param_get_string,
};
module_param_cb(pen_raw, &nvt_pen_raw_ops, &pen_raw_string, 0644);
MODULE_PARM_DESC(pen_raw, "诊断：下发固件命令，格式 cmd sub arg0 arg1（十六进制）");

static unsigned int pen_heartbeat_ms = 500;
module_param_cb(pen_heartbeat_ms, &nvt_pen_uint_ops, &pen_heartbeat_ms, 0644);
MODULE_PARM_DESC(pen_heartbeat_ms, "笔扫描心跳间隔，毫秒，0 关闭");

static unsigned int gesture_enable;
module_param(gesture_enable, uint, 0644);
MODULE_PARM_DESC(gesture_enable, "双击唤醒手势：0 关闭，1 使能");

static unsigned int dump_pen_count;
module_param(dump_pen_count, uint, 0644);
MODULE_PARM_DESC(dump_pen_count, "输出接下来 N 帧笔扫描原始数据");

static unsigned int dump_pen_stride = 1;
module_param(dump_pen_stride, uint, 0644);
MODULE_PARM_DESC(dump_pen_stride, "笔帧导出的抽帧间隔");

static unsigned int pen_dump_seq;

static unsigned int nvt_frame_read_len(void)
{
	unsigned int len = READ_ONCE(frame_len);

	if (len < NVT_FRAME_LEN)
		len = NVT_FRAME_LEN;
	if (len > NVT_FRAME_MAX_LEN)
		len = NVT_FRAME_MAX_LEN;

	return len;
}

int nvt_page_write(struct spi_device *spi, u32 addr)
{
	u8 tx[3] = {
		NVT_PAGE_WRITE,
		(addr >> 15) & 0x7F,
		(addr >> 7) & 0xFF,
	};

	return spi_write(spi, tx, sizeof(tx));
}

int nvt_write(struct spi_device *spi, u32 addr, u8 val)
{
	u8 tx[2] = {
		(addr & 0x7F) | 0x80,
		val,
	};
	int ret;

	ret = nvt_page_write(spi, addr);
	if (ret)
		return ret;

	return spi_write(spi, tx, sizeof(tx));
}

int nvt_read(struct spi_device *spi, u32 addr, u8 *buf, size_t len)
{
	struct spi_transfer xfer = {
		.rx_buf = buf,
		.len = len,
	};
	struct spi_message msg;
	u8 *tx;
	int ret;

	tx = kzalloc(len, GFP_KERNEL);
	if (!tx)
		return -ENOMEM;

	tx[0] = addr & 0x7F;
	ret = nvt_page_write(spi, addr);
	if (ret)
		goto out;

	xfer.tx_buf = tx;
	spi_message_init(&msg);
	spi_message_add_tail(&xfer, &msg);
	ret = spi_sync(spi, &msg);

out:
	kfree(tx);
	return ret;
}

int nvt_write_buf(struct spi_device *spi, u32 addr,
		  const u8 *data, size_t len)
{
	u8 *tx;
	int ret;

	ret = nvt_page_write(spi, addr);
	if (ret)
		return ret;

	tx = kmalloc(len + 1, GFP_KERNEL);
	if (!tx)
		return -ENOMEM;
	tx[0] = (addr & 0x7F) | 0x80;
	memcpy(tx + 1, data, len);
	ret = spi_write(spi, tx, len + 1);
	kfree(tx);

	return ret;
}

int nvt_write_u24(struct spi_device *spi, u32 addr, u32 val)
{
	u8 buf[3] = { val & 0xFF, (val >> 8) & 0xFF, (val >> 16) & 0xFF };

	return nvt_write_buf(spi, addr, buf, sizeof(buf));
}

int nvt_write_u32(struct spi_device *spi, u32 addr, u32 val)
{
	u8 buf[4] = { val & 0xFF, (val >> 8) & 0xFF,
		      (val >> 16) & 0xFF, (val >> 24) & 0xFF };

	return nvt_write_buf(spi, addr, buf, sizeof(buf));
}

int nvt_send_fw_cmd(struct nvt_data *ts, u8 cmd, u8 subcmd,
		    u8 arg0, u8 arg1)
{
	u8 payload[6];
	u8 rbuf[3];
	u8 stamp = ts->pen_stamp;
	unsigned int i;
	int ret;

	payload[0] = cmd;
	payload[1] = subcmd;
	payload[2] = arg0;
	payload[3] = arg1;
	payload[4] = stamp;
	payload[5] = (u8)(~(cmd + subcmd + arg0 + arg1 + stamp)) + 1;

	ret = nvt_write_buf(ts->spi, NVT_REG_CMD, payload, sizeof(payload));
	if (ret)
		return ret;

	for (i = 0; i < NVT_FW_CMD_RETRIES; i++) {
		mdelay(1);
		ret = nvt_read(ts->spi, NVT_REG_FW_STAMP, rbuf, sizeof(rbuf));
		if (ret)
			return ret;
		if (rbuf[2] == stamp) {
			ts->pen_stamp = (stamp + 1) & 0x0f;
			/* stamp 域宽 4 位，50ms 间隔由固件状态切换周期决定 */
			msleep(50);
			return 0;
		}
	}

	dev_warn_ratelimited(&ts->spi->dev,
			     "pen cmd %02x %02x %02x %02x stamp %02x: readback %02x\n",
			     cmd, subcmd, arg0, arg1, stamp, rbuf[2]);
	return -ETIMEDOUT;
}

int nvt_read_frame(struct nvt_data *ts)
{
	struct spi_transfer xfer = {
		.tx_buf = ts->tx_buf,
		.rx_buf = ts->rx_buf,
		.len = nvt_frame_read_len(),
	};
	struct spi_message msg;

	spi_message_init(&msg);
	spi_message_add_tail(&xfer, &msg);

	return spi_sync(ts->spi, &msg);
}

static void nvt_irq_disable(struct nvt_data *ts)
{
	if (!ts->irq_enabled)
		return;

	disable_irq(ts->spi->irq);
	ts->irq_enabled = false;
}

static void nvt_irq_enable(struct nvt_data *ts)
{
	if (ts->irq_enabled)
		return;

	enable_irq(ts->spi->irq);
	ts->irq_enabled = true;
}

static int nvt_spi_set_speed(struct nvt_data *ts, u32 hz)
{
	ts->spi->max_speed_hz = hz;
	return spi_setup(ts->spi);
}

static void nvt_spi_note_fail(struct nvt_data *ts)
{
	if (!READ_ONCE(ts->spi_boosted))
		return;

	if (++ts->spi_fail_streak >= NVT_SPI_FAIL_LIMIT) {
		ts->spi_fail_streak = 0;
		schedule_delayed_work(&ts->spi_fallback_work, 0);
	}
}

static void nvt_spi_note_ok(struct nvt_data *ts)
{
	ts->spi_fail_streak = 0;
}

static void nvt_spi_fallback_work(struct work_struct *work)
{
	struct nvt_data *ts = container_of(work, struct nvt_data,
					   spi_fallback_work.work);
	int ret;

	mutex_lock(&ts->power_lock);
	if (!ts->spi_boosted)
		goto out;

	nvt_irq_disable(ts);
	ret = nvt_spi_set_speed(ts, NVT_SPI_DOWNLOAD_HZ);
	if (!ret) {
		ts->spi_boosted = false;
		ts->spi_boost_disabled = true;
		dev_warn(&ts->spi->dev,
			 "SPI frame clock fallback to %u Hz\n",
			 NVT_SPI_DOWNLOAD_HZ);
	} else {
		dev_err(&ts->spi->dev,
			"SPI frame clock fallback failed: %d\n", ret);
	}
	if (ts->panel_on && ts->afe_ready)
		nvt_irq_enable(ts);
out:
	mutex_unlock(&ts->power_lock);
}

static int nvt_afe_wait_ready(struct nvt_data *ts)
{
	unsigned int i;
	int ret;

	for (i = 0; i < NVT_AFE_POLL_TRIES; i++) {
		ret = nvt_read_frame(ts);
		if (ret)
			return ret;

		if (nvt_frame_valid(ts->rx_buf) ||
		    nvt_pen_frame(ts->rx_buf, nvt_frame_read_len()))
			return 0;

		msleep(NVT_AFE_POLL_MS);
	}

	return -ETIMEDOUT;
}

static void nvt_stop_hardware(struct nvt_data *ts)
{
	mutex_lock(&ts->power_lock);
	nvt_irq_disable(ts);
	if (ts->gesture_active) {
		ts->gesture_active = false;
		disable_irq_wake(ts->spi->irq);
	}
	ts->panel_on = false;
	WRITE_ONCE(ts->reinit_pending, false);
	mutex_unlock(&ts->power_lock);

	cancel_delayed_work_sync(&ts->resume_work);
	cancel_delayed_work_sync(&ts->spi_fallback_work);

	mutex_lock(&ts->power_lock);
	nvt_release_contacts(ts);
	nvt_reset_touch_baseline(ts);
	nvt_release_pen(ts);
	ts->afe_ready = false;
	ts->spi_boosted = false;
	ts->spi_fail_streak = 0;
	ts->bad_frames = 0;
	ts->dead_frames = 0;
	ts->bad_since = 0;
	gpiod_set_value_cansleep(ts->reset_gpio, 0);
	mutex_unlock(&ts->power_lock);
}

static void nvt_resume_work(struct work_struct *work)
{
	struct nvt_data *ts = container_of(work, struct nvt_data,
					   resume_work.work);
	bool pen_cmd_restart = false;
	int ret;

	mutex_lock(&ts->power_lock);

	if (!ts->panel_on)
		goto out;

	if (ts->afe_ready) {
		WRITE_ONCE(ts->reinit_pending, false);
		goto out;
	}

	nvt_irq_disable(ts);

	if (ts->init_retries >= NVT_INIT_RETRIES) {
		dev_err(&ts->spi->dev,
			"AFE init failed %u times, giving up until next panel cycle\n",
			ts->init_retries);
		goto out;
	}

	ts->init_retries++;
	/* 固件下载与 AFE 初始化受限于下载时钟，帧读取阶段允许提升时钟 */
	ret = nvt_spi_set_speed(ts, NVT_SPI_DOWNLOAD_HZ);
	if (!ret) {
		ts->spi_boosted = false;
		ret = nvt_hw_init(ts);
	}
	if (!ret)
		ret = nvt_afe_wait_ready(ts);

	if (!ret) {
		ts->afe_ready = true;
		ts->bad_frames = 0;
		ts->dead_frames = 0;
		ts->bad_since = 0;
		WRITE_ONCE(ts->reinit_pending, false);
		ts->pen_enable_applied = 0;
		ts->pen_status_applied = 0xFF;
		ts->pen_freq_applied = 0xFFFF;
		ts->pen_id_applied = 0;
		ts->pen_heartbeat_until = 0;
		if (!ts->spi_boost_disabled) {
			ret = nvt_spi_set_speed(ts, NVT_SPI_FRAME_HZ);
			if (!ret) {
				ts->spi_boosted = true;
				dev_info(&ts->spi->dev,
					 "SPI frame clock %u Hz\n",
					 NVT_SPI_FRAME_HZ);
			} else {
				ts->spi_boost_disabled = true;
				dev_warn(&ts->spi->dev,
					 "SPI frame clock boost failed: %d\n",
					 ret);
				nvt_spi_set_speed(ts, NVT_SPI_DOWNLOAD_HZ);
			}
		}
		nvt_reset_touch_baseline(ts);
		nvt_irq_enable(ts);
		dev_info(&ts->spi->dev, "AFE ready (attempt %u)\n",
			 ts->init_retries);
		ts->init_retries = 0;
		pen_cmd_restart = true;
		goto out;
	}

	dev_warn(&ts->spi->dev, "AFE init attempt %u failed: %d\n",
		 ts->init_retries, ret);

	if (ts->init_retries < NVT_INIT_RETRIES)
		schedule_delayed_work(&ts->resume_work,
				      msecs_to_jiffies(NVT_INIT_RETRY_MS));

out:
	mutex_unlock(&ts->power_lock);
	if (pen_cmd_restart)
		schedule_delayed_work(&ts->pen_cmd_work, 0);
}

static void nvt_schedule_reinit(struct nvt_data *ts)
{
	if (READ_ONCE(ts->reinit_pending))
		return;

	WRITE_ONCE(ts->reinit_pending, true);
	schedule_delayed_work(&ts->resume_work, 0);
}

static int nvt_pen_set_hpp3(struct nvt_data *ts, bool enable)
{
	int ret;

	ret = nvt_send_fw_cmd(ts, NVT_FW_CMD_STYLUS_STATUS,
			      NVT_FW_HANDSHAKE, NVT_STYLUS_CMD_DISABLE, 0x00);
	if (ret)
		return ret;
	if (!enable)
		return 0;

	ret = nvt_send_fw_cmd(ts, NVT_FW_CMD_FORCE_IDLE,
			      NVT_FW_HANDSHAKE, 0x00, 0x00);
	if (ret)
		return ret;

	ret = nvt_send_fw_cmd(ts, NVT_FW_CMD_STYLUS_STATUS,
			      NVT_FW_HANDSHAKE, NVT_STYLUS_CMD_ENABLE, 0x00);
	if (ret)
		return ret;

	/* 两次 ENABLE 对应 HPP3.0 协议要求的重复下发 */
	return nvt_send_fw_cmd(ts, NVT_FW_CMD_STYLUS_STATUS,
			       NVT_FW_HANDSHAKE, NVT_STYLUS_CMD_ENABLE, 0x00);
}

int nvt_pen_link_attach(void)
{
	struct nvt_data *ts;
	int ret = 0;

	mutex_lock(&nvt_cmd_lock);
	ts = nvt_cmd_ctx;
	if (!ts) {
		ret = -ENODEV;
		goto out;
	}

	WRITE_ONCE(pen_status, 1);
	schedule_delayed_work(&ts->pen_cmd_work, 0);
out:
	mutex_unlock(&nvt_cmd_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(nvt_pen_link_attach);

void nvt_pen_link_detach(void)
{
	struct nvt_data *ts;

	mutex_lock(&nvt_cmd_lock);
	ts = nvt_cmd_ctx;
	if (ts) {
		WRITE_ONCE(pen_status, 0);
		WRITE_ONCE(pen_enable, 0);
		WRITE_ONCE(pen_freq, 0xFFFF);
		schedule_delayed_work(&ts->pen_cmd_work, 0);
		nvt_release_pen(ts);
		ts->pen_eraser = false;
	}
	mutex_unlock(&nvt_cmd_lock);
}
EXPORT_SYMBOL_GPL(nvt_pen_link_detach);

void nvt_pen_link_freq(unsigned int freq)
{
	struct nvt_data *ts;
	bool changed = false;

	mutex_lock(&nvt_cmd_lock);
	ts = nvt_cmd_ctx;
	if (ts && READ_ONCE(pen_status) == 1) {
		if (READ_ONCE(pen_freq) != freq) {
			bool first = READ_ONCE(pen_freq) == 0xFFFF;

			WRITE_ONCE(pen_freq, freq);
			changed = true;
			if (first && READ_ONCE(pen_enable) != 1) {
				WRITE_ONCE(pen_enable, 1);
				changed = true;
			}
		}
		if (changed)
			schedule_delayed_work(&ts->pen_cmd_work, 0);
	}
	mutex_unlock(&nvt_cmd_lock);
}
EXPORT_SYMBOL_GPL(nvt_pen_link_freq);

void nvt_pen_link_pressure(unsigned int pressure)
{
	struct nvt_data *ts;

	mutex_lock(&nvt_cmd_lock);
	ts = nvt_cmd_ctx;
	if (ts)
		nvt_pen_hid_pressure(ts, pressure);
	mutex_unlock(&nvt_cmd_lock);
}
EXPORT_SYMBOL_GPL(nvt_pen_link_pressure);

void nvt_pen_link_tap(void)
{
	struct nvt_data *ts;

	mutex_lock(&nvt_cmd_lock);
	ts = nvt_cmd_ctx;
	if (ts)
		nvt_pen_hid_tap(ts);
	mutex_unlock(&nvt_cmd_lock);
}
EXPORT_SYMBOL_GPL(nvt_pen_link_tap);

#define NVT_PEN_CMD_POLL_MS	200

static void nvt_pen_cmd_work(struct work_struct *work)
{
	struct nvt_data *ts = container_of(work, struct nvt_data,
					   pen_cmd_work.work);
	unsigned int enable, status, freq, heartbeat_ms;
	bool reschedule = false;
	bool irq_paused = false;
	int ret;

	mutex_lock(&ts->power_lock);

	if (!ts->panel_on || !ts->afe_ready)
		goto out;

	enable = READ_ONCE(pen_enable);
	status = READ_ONCE(pen_status);
	freq = READ_ONCE(pen_freq);
	heartbeat_ms = READ_ONCE(pen_heartbeat_ms);

	nvt_irq_disable(ts);
	irq_paused = true;

	if (status <= 2 && status != ts->pen_status_applied) {
		ret = nvt_send_fw_cmd(ts, NVT_FW_CMD_STYLUS_STATUS,
				      NVT_FW_HANDSHAKE,
				      NVT_STYLUS_CMD_STATUS, status);
		dev_info(&ts->spi->dev, "pen status %u: %d\n", status, ret);
		if (!ret)
			ts->pen_status_applied = status;
	}

	if (enable == 1 && freq != 0xFFFF &&
	    freq != ts->pen_freq_applied) {
		ret = nvt_send_fw_cmd(ts, NVT_FW_CMD_STYLUS_PARAM,
				      NVT_STYLUS_PARAM_FREQ,
				      freq >> 8, freq);
		dev_info(&ts->spi->dev, "pen freq %04x: %d\n", freq, ret);
		if (!ret)
			ts->pen_freq_applied = freq;
	}

	if (enable == 1 && ts->pen_id_applied != NVT_PEN_ID) {
		ret = nvt_send_fw_cmd(ts, NVT_FW_CMD_STYLUS_PARAM,
				      NVT_STYLUS_PARAM_ID, NVT_PEN_ID, 0);
		dev_info(&ts->spi->dev, "pen id %u: %d\n", NVT_PEN_ID, ret);
		if (!ret)
			ts->pen_id_applied = NVT_PEN_ID;
	}

	if (enable == 1 && heartbeat_ms &&
	    time_after_eq(jiffies, ts->pen_heartbeat_until)) {
		ret = nvt_send_fw_cmd(ts, NVT_FW_CMD_KEEPALIVE,
				      NVT_FW_HANDSHAKE, 0x02, 0x00);
		if (!ret)
			ts->pen_heartbeat_until = jiffies +
						  msecs_to_jiffies(heartbeat_ms);
	}

	if (enable <= 1 && enable != ts->pen_enable_applied) {
		ret = nvt_pen_set_hpp3(ts, enable == 1);
		dev_info(&ts->spi->dev, "pen hpp3.0 %s: %d\n",
			 enable ? "enable" : "disable", ret);
		if (!ret) {
			ts->pen_enable_applied = enable;
			if (enable) {
				ts->pen_status_applied = 0xFF;
			} else {
				ts->pen_freq_applied = 0xFFFF;
				ts->pen_id_applied = 0;
				ts->pen_heartbeat_until = 0;
			}
		}
	}

	reschedule = (enable <= 1 && enable != ts->pen_enable_applied) ||
		     (status <= 2 && status != ts->pen_status_applied) ||
		     (enable == 1 && freq != 0xFFFF &&
		      freq != ts->pen_freq_applied) ||
		     (enable == 1 && ts->pen_id_applied != NVT_PEN_ID) ||
		     (enable == 1 && heartbeat_ms != 0);

out:
	if (irq_paused)
		nvt_irq_enable(ts);
	mutex_unlock(&ts->power_lock);
	if (reschedule)
		schedule_delayed_work(&ts->pen_cmd_work,
				      msecs_to_jiffies(NVT_PEN_CMD_POLL_MS));
}

static void nvt_frame_ok(struct nvt_data *ts)
{
	ts->bad_frames = 0;
	ts->dead_frames = 0;
	ts->bad_since = 0;

	if (ts->afe_ready)
		return;

	dev_info(&ts->spi->dev, "AFE frame ready\n");
	ts->afe_ready = true;
	ts->init_retries = 0;
}

static void nvt_frame_publish(struct nvt_data *ts, unsigned int len)
{
	len = min(len, (unsigned int)sizeof(ts->frame_snapshot));

	mutex_lock(&ts->frame_lock);
	memcpy(ts->frame_snapshot, ts->rx_buf, len);
	ts->frame_snapshot_len = len;
	ts->frame_seq++;
	mutex_unlock(&ts->frame_lock);
}

static int nvt_send_gesture_cmd(struct nvt_data *ts)
{
	/* 0xD0 0x13 对应固件双击唤醒进入命令 */
	u8 tx[2] = { 0xD0, 0x13 };

	return spi_write(ts->spi, tx, sizeof(tx));
}

static void nvt_handle_gesture_irq(struct nvt_data *ts)
{
	int ret;

	ret = nvt_read_frame(ts);
	if (ret)
		return;

	nvt_frame_publish(ts, nvt_frame_read_len());
	/* 状态字节高 5 位等于 15 表示双击唤醒事件 */
	if (nvt_status_valid(ts->rx_buf) || (ts->rx_buf[2] >> 3) != 15)
		return;

	disable_irq_nosync(ts->spi->irq);
	ts->irq_enabled = false;
	ts->gesture_active = false;
	disable_irq_wake(ts->spi->irq);
	input_report_key(ts->input, KEY_WAKEUP, 1);
	input_sync(ts->input);
	input_report_key(ts->input, KEY_WAKEUP, 0);
	input_sync(ts->input);
	pm_wakeup_event(&ts->spi->dev, 2000);
}

static irqreturn_t nvt_irq(int irq, void *data)
{
	struct nvt_data *ts = data;
	unsigned int len;
	int ret;

	if (READ_ONCE(ts->reinit_pending))
		return IRQ_HANDLED;

	if (ts->gesture_active) {
		nvt_handle_gesture_irq(ts);
		return IRQ_HANDLED;
	}

	ret = nvt_read_frame(ts);
	if (ret) {
		dev_warn_ratelimited(&ts->spi->dev,
				     "frame read failed: %d, retrying\n", ret);
		ret = nvt_read_frame(ts);
	}
	if (ret) {
		dev_err_ratelimited(&ts->spi->dev, "frame read failed: %d\n",
				    ret);
		nvt_spi_note_fail(ts);
		goto bad;
	}

	if (!nvt_pen_frame(ts->rx_buf, nvt_frame_read_len()) &&
	    !nvt_frame_valid(ts->rx_buf)) {
		ret = nvt_read_frame(ts);
		if (ret) {
			dev_err_ratelimited(&ts->spi->dev,
					    "frame read failed: %d\n", ret);
			nvt_spi_note_fail(ts);
			goto bad;
		}
	}

	if (nvt_status_valid(ts->rx_buf))
		nvt_spi_note_ok(ts);
	else
		nvt_spi_note_fail(ts);

	len = nvt_frame_read_len();

	nvt_frame_publish(ts, len);

	if (dump_raw) {
		dump_raw--;
		print_hex_dump(KERN_INFO, "nvt-frame: ", DUMP_PREFIX_OFFSET,
			       16, 1, ts->rx_buf, len, false);
	}

	if (nvt_pen_frame(ts->rx_buf, len)) {
		unsigned int remaining = READ_ONCE(dump_pen_count);
		unsigned int stride = READ_ONCE(dump_pen_stride);

		pen_sync_count++;

		if (remaining && !(pen_dump_seq++ % max(stride, 1u))) {
			WRITE_ONCE(dump_pen_count, remaining - 1);
			print_hex_dump(KERN_INFO, "nvt-pen-frame: ",
				       DUMP_PREFIX_OFFSET, 16, 1,
				       ts->rx_buf, len, false);
		}

		nvt_frame_ok(ts);
		/* 固件分时输出笔扫描帧与触控帧，两类触点构成互斥状态 */
		nvt_process_pen_frame(ts, len);
		if (ts->touch_active)
			nvt_release_contacts(ts);
		return IRQ_HANDLED;
	}

	if (ts->pen_active &&
	    time_after(jiffies, ts->pen_last +
		       msecs_to_jiffies(NVT_PEN_RELEASE_MS)))
		nvt_release_pen(ts);

	if (!nvt_frame_valid(ts->rx_buf))
		goto bad;

	nvt_frame_ok(ts);

	if (ts->pen_active) {
		if (ts->touch_active)
			nvt_release_contacts(ts);
		return IRQ_HANDLED;
	}

	nvt_process_frame(ts);
	return IRQ_HANDLED;

bad:
	dev_dbg_ratelimited(&ts->spi->dev, "invalid frame: %*phN\n",
			    8, ts->rx_buf);
	if (dump_frames) {
		dump_frames--;
		nvt_dump_frame(ts);
	}
	ts->bad_frames++;
	if (ts->afe_ready && ts->bad_frames >= NVT_AFE_LOST_FRAMES) {
		dev_warn_ratelimited(&ts->spi->dev,
				     "AFE frame unavailable, releasing touch\n");
		nvt_release_contacts(ts);
		ts->afe_ready = false;
	}

	if (nvt_status_valid(ts->rx_buf)) {
		ts->dead_frames = 0;
		if (!ts->bad_since) {
			ts->bad_since = jiffies;
		} else if (time_after(jiffies, ts->bad_since +
				      msecs_to_jiffies(NVT_SETTLE_MAX_MS))) {
			ts->bad_since = jiffies;
			nvt_schedule_reinit(ts);
		}
	} else {
		ts->bad_since = 0;
		if (++ts->dead_frames >= NVT_BAD_FRAME_LIMIT) {
			ts->dead_frames = 0;
			dev_warn_ratelimited(&ts->spi->dev,
					     "invalid frame limit reached, reinitializing AFE\n");
			nvt_schedule_reinit(ts);
		}
	}

	return IRQ_HANDLED;
}

static int nvt_panel_resume(struct drm_panel_follower *follower)
{
	struct nvt_data *ts = container_of(follower, struct nvt_data, follower);

	mutex_lock(&ts->power_lock);
	if (ts->gesture_active) {
		ts->gesture_active = false;
		disable_irq_wake(ts->spi->irq);
	}
	ts->panel_on = true;
	ts->init_retries = 0;
	ts->bad_frames = 0;
	ts->dead_frames = 0;
	ts->bad_since = 0;
	WRITE_ONCE(ts->reinit_pending, false);
	mutex_unlock(&ts->power_lock);

	schedule_delayed_work(&ts->resume_work, 0);
	return 0;
}

static int nvt_enter_gesture(struct nvt_data *ts)
{
	int ret;

	if (!READ_ONCE(gesture_enable))
		return 0;

	mutex_lock(&ts->power_lock);
	if (!ts->panel_on || !ts->afe_ready) {
		mutex_unlock(&ts->power_lock);
		return 0;
	}

	nvt_irq_disable(ts);
	nvt_release_contacts(ts);
	nvt_reset_touch_baseline(ts);
	nvt_release_pen(ts);
	ret = nvt_send_gesture_cmd(ts);
	if (ret) {
		nvt_irq_enable(ts);
		mutex_unlock(&ts->power_lock);
		dev_warn(&ts->spi->dev, "gesture cmd failed: %d\n", ret);
		return 0;
	}

	ts->panel_on = false;
	ts->afe_ready = false;
	ts->gesture_active = true;
	enable_irq_wake(ts->spi->irq);
	nvt_irq_enable(ts);
	mutex_unlock(&ts->power_lock);
	return 1;
}

static int nvt_panel_suspend(struct drm_panel_follower *follower)
{
	struct nvt_data *ts = container_of(follower, struct nvt_data, follower);

	if (ts->gesture_active || nvt_enter_gesture(ts))
		return 0;

	nvt_stop_hardware(ts);
	return 0;
}

static const struct drm_panel_follower_funcs nvt_panel_follower_funcs = {
	.panel_enabled = nvt_panel_resume,
	.panel_disabling = nvt_panel_suspend,
	.panel_unpreparing = nvt_panel_suspend,
};

static void nvt_panel_follower_remove(void *data)
{
	drm_panel_remove_follower(data);
}


static int nvt_read_orientation(struct nvt_data *ts)
{
	struct device_node *np;
	int ret = 0;

	ts->orientation = DRM_MODE_PANEL_ORIENTATION_UNKNOWN;

	np = of_parse_phandle(ts->spi->dev.of_node, "panel", 0);
	if (!np)
		return 0;

	ret = of_drm_get_panel_orientation(np, &ts->orientation);
	of_node_put(np);
	if (ret == -ENODEV)
		ret = 0;

	return ret;
}

static ssize_t frame_seq_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct nvt_data *ts = dev_get_drvdata(dev);
	u64 seq;

	mutex_lock(&ts->frame_lock);
	seq = ts->frame_seq;
	mutex_unlock(&ts->frame_lock);

	return sysfs_emit(buf, "%llu\n", seq);
}
static DEVICE_ATTR_RO(frame_seq);

static ssize_t last_frame_read(struct file *file, struct kobject *kobj,
			       const struct bin_attribute *attr, char *buf,
			       loff_t off, size_t count)
{
	struct nvt_data *ts = dev_get_drvdata(kobj_to_dev(kobj));
	unsigned int len;
	ssize_t ret = 0;

	mutex_lock(&ts->frame_lock);
	len = ts->frame_snapshot_len;
	if (off < len) {
		if (count > len - off)
			count = len - off;
		memcpy(buf, ts->frame_snapshot + off, count);
		ret = count;
	}
	mutex_unlock(&ts->frame_lock);

	return ret;
}
static BIN_ATTR_RO(last_frame, NVT_FRAME_MAX_LEN);

static int nvt_frame_sysfs_init(struct nvt_data *ts)
{
	int error;

	error = device_create_bin_file(&ts->spi->dev, &bin_attr_last_frame);
	if (error)
		return error;

	error = device_create_file(&ts->spi->dev, &dev_attr_frame_seq);
	if (error)
		device_remove_bin_file(&ts->spi->dev, &bin_attr_last_frame);

	return error;
}

static void nvt_frame_sysfs_exit(void *data)
{
	struct nvt_data *ts = data;

	device_remove_file(&ts->spi->dev, &dev_attr_frame_seq);
	device_remove_bin_file(&ts->spi->dev, &bin_attr_last_frame);
}

static int nvt_probe(struct spi_device *spi)
{
	struct nvt_data *ts;
	struct input_dev *input, *pen;
	u32 width, height;
	int error;

	ts = devm_kzalloc(&spi->dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->spi = spi;
	error = nvt_spi_set_speed(ts, NVT_SPI_DOWNLOAD_HZ);
	if (error)
		return dev_err_probe(&spi->dev, error,
				     "set SPI download clock\n");
	mutex_init(&ts->power_lock);
	mutex_init(&ts->frame_lock);
	INIT_DELAYED_WORK(&ts->resume_work, nvt_resume_work);
	INIT_DELAYED_WORK(&ts->pen_cmd_work, nvt_pen_cmd_work);
	INIT_DELAYED_WORK(&ts->spi_fallback_work, nvt_spi_fallback_work);
	ts->pen_enable_applied = 0;
	ts->pen_status_applied = 0xFF;
	ts->pen_freq_applied = 0xFFFF;
	ts->pen_id_applied = 0;

	ts->tx_buf = devm_kzalloc(&spi->dev, NVT_FRAME_MAX_LEN, GFP_KERNEL);
	ts->rx_buf = devm_kzalloc(&spi->dev, NVT_FRAME_MAX_LEN, GFP_KERNEL);
	if (!ts->tx_buf || !ts->rx_buf)
		return -ENOMEM;

	ts->tx_buf[0] = NVT_CMD_GET_FRAME;

	ts->reset_gpio = devm_gpiod_get(&spi->dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ts->reset_gpio))
		return dev_err_probe(&spi->dev, PTR_ERR(ts->reset_gpio),
				     "reset gpio\n");

	ts->x_max = NVT_DEFAULT_WIDTH;
	ts->y_max = NVT_DEFAULT_HEIGHT;
	device_property_read_u32(&spi->dev, "touchscreen-size-x", &ts->x_max);
	device_property_read_u32(&spi->dev, "touchscreen-size-y", &ts->y_max);
	if (ts->x_max < 2 || ts->y_max < 2)
		return dev_err_probe(&spi->dev, -EINVAL,
				     "invalid touchscreen size %ux%u\n",
				     ts->x_max, ts->y_max);

	if (spi->irq <= 0)
		return dev_err_probe(&spi->dev, -EINVAL, "missing interrupt\n");

	error = nvt_read_orientation(ts);
	if (error)
		return dev_err_probe(&spi->dev, error, "panel orientation\n");

	nvt_logical_size(ts, &width, &height);

	input = devm_input_allocate_device(&spi->dev);
	if (!input)
		return -ENOMEM;

	input->name = "Novatek N9Z Touchscreen";
	input->id.bustype = BUS_SPI;
	input->id.vendor = 0x0603;
	input->id.product = 0x9A09;
	input_set_abs_params(input, ABS_MT_POSITION_X, 0,
			     width * NVT_COORD_SCALE - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0,
			     height * NVT_COORD_SCALE - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_PRESSURE, 0, 255, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, NVT_MAJOR_MAX, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MINOR, 0, NVT_MAJOR_MAX, 0, 0);
	input_set_abs_params(input, ABS_MT_ORIENTATION, -NVT_ORIENTATION_MAX,
			     NVT_ORIENTATION_MAX, 0, 0);
	input_set_capability(input, EV_KEY, KEY_WAKEUP);

	error = input_mt_init_slots(input, NVT_MAX_TOUCH,
				    INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (error)
		return dev_err_probe(&spi->dev, error, "init mt slots\n");

	error = input_register_device(input);
	if (error)
		return dev_err_probe(&spi->dev, error, "register input\n");

	pen = devm_input_allocate_device(&spi->dev);
	if (!pen)
		return -ENOMEM;

	pen->name = "Novatek N9Z Stylus";
	pen->id.bustype = BUS_SPI;
	pen->id.vendor = 0x0603;
	pen->id.product = 0x9A0A;
	input_set_abs_params(pen, ABS_X, 0, width * NVT_COORD_SCALE - 1, 0, 0);
	input_set_abs_params(pen, ABS_Y, 0, height * NVT_COORD_SCALE - 1, 0, 0);
	input_set_abs_params(pen, ABS_PRESSURE, 0, NVT_PEN_PRESSURE_MAX, 0, 0);
	input_set_capability(pen, EV_KEY, BTN_TOOL_PEN);
	input_set_capability(pen, EV_KEY, BTN_TOUCH);
	input_set_capability(pen, EV_KEY, BTN_TOOL_RUBBER);
	__set_bit(INPUT_PROP_DIRECT, pen->propbit);

	error = input_register_device(pen);
	if (error)
		return dev_err_probe(&spi->dev, error, "register pen input\n");

	ts->pen_input = pen;
	ts->input = input;
	spi_set_drvdata(spi, ts);

	error = devm_add_action_or_reset(&spi->dev, nvt_frame_sysfs_exit, ts);
	if (error)
		return error;
	error = nvt_frame_sysfs_init(ts);
	if (error)
		return dev_err_probe(&spi->dev, error, "create frame attrs\n");

	error = devm_request_threaded_irq(&spi->dev, spi->irq, NULL, nvt_irq,
					  IRQF_ONESHOT | IRQF_TRIGGER_FALLING |
					  IRQF_NO_AUTOEN, "nvt-n9z", ts);
	if (error)
		return dev_err_probe(&spi->dev, error, "request irq\n");

	ts->irq_enabled = false;
	device_init_wakeup(&spi->dev, true);
	ts->follower.funcs = &nvt_panel_follower_funcs;

	error = drm_panel_add_follower(&spi->dev, &ts->follower);
	if (error == -ENODEV) {
		dev_warn(&spi->dev, "no panel link, initializing immediately\n");
		mutex_lock(&ts->power_lock);
		ts->panel_on = true;
		ts->init_retries = 0;
		mutex_unlock(&ts->power_lock);
		schedule_delayed_work(&ts->resume_work, 0);
	} else if (error) {
		return dev_err_probe(&spi->dev, error, "add panel follower\n");
	} else {
		error = devm_add_action_or_reset(&spi->dev, nvt_panel_follower_remove,
						 &ts->follower);
		if (error)
			return dev_err_probe(&spi->dev, error, "track panel follower\n");
	}

	mutex_lock(&nvt_cmd_lock);
	nvt_cmd_ctx = ts;
	mutex_unlock(&nvt_cmd_lock);

	schedule_delayed_work(&ts->pen_cmd_work, 0);

	dev_info(&spi->dev, "Novatek N9Z ready, %dx%d nodes, logical %ux%u\n",
		 NVT_COLS, NVT_ROWS, width, height);
	return 0;
}

static void nvt_remove(struct spi_device *spi)
{
	struct nvt_data *ts = spi_get_drvdata(spi);

	mutex_lock(&nvt_cmd_lock);
	nvt_cmd_ctx = NULL;
	mutex_unlock(&nvt_cmd_lock);

	cancel_delayed_work_sync(&ts->pen_cmd_work);
	nvt_stop_hardware(ts);
}

static const struct of_device_id nvt_of_match[] = {
	{ .compatible = "novatek,n9z-spi" },
	{ }
};
MODULE_DEVICE_TABLE(of, nvt_of_match);

static const struct spi_device_id nvt_spi_ids[] = {
	{ .name = "n9z-spi" },
	{ }
};
MODULE_DEVICE_TABLE(spi, nvt_spi_ids);

static struct spi_driver nvt_driver = {
	.driver = {
		.name = "novatek-n9z",
		.of_match_table = nvt_of_match,
	},
	.probe = nvt_probe,
	.remove = nvt_remove,
	.id_table = nvt_spi_ids,
};
module_spi_driver(nvt_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Novatek N9Z series SPI touchscreen driver");
