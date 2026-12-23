// SPDX-License-Identifier: GPL-2.0
#include <linux/hid.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/unaligned.h>

#include "hid-ids.h"

#define HPP_REPORT_PRESSURE	0x55
#define HPP_REPORT_FREQ		0x58
#define HPP_REPORT_TAP		0x02

#define HPP_TAP_WINDOW_MS	100

struct hpp_hid_pencil {
	unsigned long tap_at;
};

int nvt_pen_link_attach(void);
void nvt_pen_link_detach(void);
void nvt_pen_link_freq(unsigned int freq);
void nvt_pen_link_pressure(unsigned int pressure);
void nvt_pen_link_tap(void);

static int hpp_hid_pencil_raw_event(struct hid_device *hdev,
				   struct hid_report *report, u8 *data, int size)
{
	struct hpp_hid_pencil *hp = hid_get_drvdata(hdev);
	bool pressed = false;
	int i;

	switch (report->id) {
	case HPP_REPORT_PRESSURE: {
		u16 pressure;

		if (size < 5)
			break;
		if (data[1] < 0xf2 && data[2] < 0xf2)
			nvt_pen_link_freq((data[1] << 8) | data[2]);
		pressure = (u16)get_unaligned_le16(data + 3);
		if (!pressure && size >= 9)
			pressure = (u16)get_unaligned_le16(data + 7);
		nvt_pen_link_pressure(pressure);
		break;
	}

	case HPP_REPORT_FREQ:
		if (size < 7)
			break;
		if (data[5] < 0xf2 && data[6] < 0xf2)
			nvt_pen_link_freq((data[5] << 8) | data[6]);
		break;

	case HPP_REPORT_TAP:
		for (i = 2; i < size; i++)
			if (data[i])
				pressed = true;
		if (!pressed)
			break;
		if (time_before(jiffies,
				hp->tap_at + msecs_to_jiffies(HPP_TAP_WINDOW_MS)))
			break;
		hp->tap_at = jiffies;
		nvt_pen_link_tap();
		break;

	default:
		break;
	}

	return 0;
}

static int hpp_hid_pencil_probe(struct hid_device *hdev,
			       const struct hid_device_id *id)
{
	struct hpp_hid_pencil *hp;
	int ret;

	hp = devm_kzalloc(&hdev->dev, sizeof(*hp), GFP_KERNEL);
	if (!hp)
		return -ENOMEM;

	ret = nvt_pen_link_attach();
	if (ret)
		return ret == -ENODEV ? -EPROBE_DEFER : ret;

	hid_set_drvdata(hdev, hp);

	ret = hid_parse(hdev);
	if (ret)
		goto detach;

	ret = hid_hw_start(hdev, HID_CONNECT_HIDRAW);
	if (ret)
		goto detach;

	ret = hid_hw_open(hdev);
	if (ret)
		goto stop;

	return 0;

stop:
	hid_hw_stop(hdev);
detach:
	nvt_pen_link_detach();
	return ret;
}

static void hpp_hid_pencil_remove(struct hid_device *hdev)
{
	hid_hw_close(hdev);
	hid_hw_stop(hdev);
	nvt_pen_link_detach();
}

static const struct hid_device_id hpp_hid_pencil_devices[] = {
	{ HID_DEVICE(BUS_BLUETOOTH, HID_GROUP_ANY, USB_VENDOR_ID_HUAWEI,
		     USB_DEVICE_ID_HUAWEI_MPENCIL3) },
	{ }
};
MODULE_DEVICE_TABLE(hid, hpp_hid_pencil_devices);

static struct hid_driver hpp_hid_pencil_driver = {
	.name = "hpp-hid-pencil",
	.id_table = hpp_hid_pencil_devices,
	.probe = hpp_hid_pencil_probe,
	.remove = hpp_hid_pencil_remove,
	.raw_event = hpp_hid_pencil_raw_event,
};
module_hid_driver(hpp_hid_pencil_driver);

MODULE_DESCRIPTION("HPP3.0 active pencil HID bridge for Novatek N9Z touch controller");
MODULE_LICENSE("GPL");
