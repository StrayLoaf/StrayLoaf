// SPDX-License-Identifier: GPL-2.0

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/math.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "novatek-n9z.h"

static u32 nvt_rd32(const u8 *p)
{
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24);
}

static int nvt_parse_fw(struct device *dev, const struct firmware *fw,
			struct nvt_fw_seg *segs)
{
	size_t pos = fw->size;
	size_t end = 0;
	int i;

	if (fw->size < 0x200) {
		dev_err(dev, "firmware too small: %zu bytes\n", fw->size);
		return -EINVAL;
	}

	for (i = 0; i < 0x31; i++) {
		if (pos < 3)
			break;
		if (!memcmp(fw->data + pos - 3, "NVT", 3) ||
		    !memcmp(fw->data + pos - 3, "MOD", 3)) {
			end = pos;
			break;
		}
		if (pos <= 0x1000)
			break;
		pos -= 0x1000;
	}
	if (!end || end > fw->size) {
		dev_err(dev, "firmware has no NVT/MOD trailer\n");
		return -EINVAL;
	}
	if (nvt_rd32(fw->data) >= end) {
		dev_err(dev, "invalid firmware header\n");
		return -EINVAL;
	}

	memset(segs, 0, sizeof(*segs) * NVT_FW_SEG_MAX);
	segs[0].bin_off = nvt_rd32(fw->data + 0x00);
	segs[0].sram = nvt_rd32(fw->data + 0x04);
	segs[0].size = nvt_rd32(fw->data + 0x08);
	segs[0].crc = nvt_rd32(fw->data + 0x18);

	segs[1].bin_off = nvt_rd32(fw->data + 0x0C);
	segs[1].sram = nvt_rd32(fw->data + 0x10);
	segs[1].size = nvt_rd32(fw->data + 0x14);
	segs[1].crc = nvt_rd32(fw->data + 0x1C);

	for (i = 2; i < 5; i++) {
		const u8 *p = fw->data + 0x30 + (i - 2) * 0x10;

		segs[i].sram = nvt_rd32(p);
		segs[i].size = nvt_rd32(p + 4);
		segs[i].bin_off = nvt_rd32(p + 8);
	}

	segs[14].sram = nvt_rd32(fw->data + 0xF0);
	segs[14].size = nvt_rd32(fw->data + 0xF4);
	segs[14].bin_off = nvt_rd32(fw->data + 0xF8);

	if (fw->size >= 0x1000 &&
	    (u8)(fw->data[fw->size - 0x1000] +
		 fw->data[fw->size - 0xFFF]) == 0xFF) {
		segs[15].sram = nvt_rd32(fw->data + 0x1F0);
		segs[15].size = nvt_rd32(fw->data + 0x1F4);
		segs[15].bin_off = nvt_rd32(fw->data + 0x1F8);
	}

	for (i = 0; i < NVT_FW_SEG_MAX; i++) {
		if (!segs[i].size)
			continue;
		if ((u64)segs[i].bin_off + segs[i].size + 1 > end) {
			dev_err(dev, "segment %d out of firmware range\n", i);
			return -EINVAL;
		}
	}

	return 0;
}

static int nvt_wait_status(struct spi_device *spi, u32 addr, u8 lo, u8 hi,
			   unsigned int retries, unsigned int delay_ms)
{
	u8 buf[8] = { 0 };
	int i, ret;

	for (i = 0; i < retries; i++) {
		memset(buf, 0, sizeof(buf));
		ret = nvt_read(spi, addr, buf, sizeof(buf));
		if (ret)
			return ret;
		if (buf[2] >= lo && buf[2] <= hi)
			return 0;
		msleep(delay_ms);
	}

	return -ETIMEDOUT;
}

static int nvt_download_firmware(struct nvt_data *ts)
{
	struct spi_device *spi = ts->spi;
	const struct firmware *fw;
	struct nvt_fw_seg segs[NVT_FW_SEG_MAX];
	unsigned int i;
	int ret;

	ret = request_firmware(&fw, "novatek/NT36523_THP1300.bin", &spi->dev);
	if (ret) {
		dev_err(&spi->dev, "cannot request firmware: %d\n", ret);
		return ret;
	}

	if (fw->size > NVT_FW_MAX_SIZE) {
		ret = -EINVAL;
		goto out;
	}

	ret = nvt_parse_fw(&spi->dev, fw, segs);
	if (ret)
		goto out;

	ret = nvt_write(spi, NVT_SW_RESET_ADDR, NVT_BOOTLOADER_ENTER);
	if (ret)
		goto out;
	usleep_range(5000, 20000);

	ret = nvt_write_u24(spi, 0x3F128, segs[0].sram);
	if (ret)
		goto out;
	ret = nvt_write_u24(spi, 0x3F118, segs[0].size);
	if (ret)
		goto out;
	ret = nvt_write_u32(spi, 0x3F100, segs[0].crc);
	if (ret)
		goto out;
	ret = nvt_write_u24(spi, 0x3F12C, segs[1].sram);
	if (ret)
		goto out;
	ret = nvt_write_u24(spi, 0x3F130, segs[1].size);
	if (ret)
		goto out;
	ret = nvt_write_u32(spi, 0x3F104, segs[1].crc);
	if (ret)
		goto out;

	ret = nvt_write(spi, NVT_REG_TX_AUTO_COPY, NVT_BOOTLOADER_ENTER);
	if (ret)
		goto out;

	for (i = 0; i < NVT_FW_SEG_MAX; i++) {
		u32 addr = segs[i].sram;
		u32 off = 0;
		size_t left;

		if (!segs[i].size)
			continue;

		left = (size_t)segs[i].size + 1;
		while (left) {
			size_t chunk = min_t(size_t, left, NVT_FW_TX_BLOCK);

			ret = nvt_write_buf(spi, addr,
					    fw->data + segs[i].bin_off + off,
					    chunk);
			if (ret)
				goto out;
			addr += chunk;
			off += chunk;
			left -= chunk;
		}
	}

	for (i = 0; i < 200; i++) {
		u8 buf[8] = { 0 };

		ret = nvt_read(spi, NVT_REG_FW_DMA_INFO, buf, 3);
		if (ret)
			goto out;
		if (!buf[2])
			break;
		usleep_range(4000, 8000);
	}
	if (i == 200) {
		ret = -ETIMEDOUT;
		goto out;
	}

	{
		u8 buf[8] = { 0 };

		ret = nvt_read(spi, NVT_REG_BLD_CRC_EN, buf, 3);
		if (ret)
			goto out;
		ret = nvt_write(spi, NVT_REG_BLD_CRC_EN, buf[2] | 0x80);
		if (ret)
			goto out;
	}

	ret = nvt_write(spi, NVT_REG_FW_STATUS, 0);
	if (ret)
		goto out;
	ret = nvt_write(spi, NVT_REG_CMD, NVT_FW_START_CMD);
	if (ret)
		goto out;

	{
		u8 buf[8] = { 0 };

		ret = nvt_read(spi, NVT_REG_BOOT_READY, buf, 3);
		if (ret)
			goto out;
		ret = nvt_write(spi, NVT_REG_BOOT_READY, buf[2] | 0x01);
		if (ret)
			goto out;
	}

	usleep_range(5000, 20000);
	ret = nvt_wait_status(spi, NVT_REG_FW_STATUS, 0xA0, 0xAF, 200, 10);
	if (ret)
		dev_err(&spi->dev, "firmware did not reach running state\n");

out:
	release_firmware(fw);
	return ret;
}

int nvt_hw_init(struct nvt_data *ts)
{
	struct spi_device *spi = ts->spi;
	u8 trim[8] = { 0 };
	int ret;

	gpiod_set_value_cansleep(ts->reset_gpio, 0);
	msleep(20);
	ret = nvt_write(spi, NVT_SW_RESET_ADDR, NVT_SW_RESET_IDLE);
	if (ret)
		return ret;
	gpiod_set_value_cansleep(ts->reset_gpio, 1);
	msleep(100);

	ret = nvt_read(spi, 0x3F004, trim, sizeof(trim));
	if (ret)
		return ret;
	if (trim[2] != 0x0A)
		dev_warn(&spi->dev, "unexpected trim id: %*phN\n",
			 (int)sizeof(trim), trim);

	return nvt_download_firmware(ts);
}
