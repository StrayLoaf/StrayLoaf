// SPDX-License-Identifier: GPL-2.0
/*
 * 通过 uinput 注入 KEY_WAKEUP，唤醒 DPMS 关闭的显示会话。
 *
 * 面板关闭后触摸 IC 同时掉电，无法用触摸唤醒；电源键由 logind 按
 * HandlePowerKey 处理，策略不固定。合成器对任意输入设备的事件都会
 * 退出 DPMS，因此用虚拟键盘发送一个无副作用的唤醒键。
 */
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int emit(int fd, unsigned int type, unsigned int code, int value)
{
	struct input_event ev = {
		.type = type,
		.code = code,
		.value = value,
	};

	return write(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev) ? 0 : -1;
}

int main(void)
{
	struct uinput_setup setup = {
		.name = "loaf-wakeup",
		.id = {
			.bustype = BUS_VIRTUAL,
			.vendor = 0x1,
			.product = 0x1,
		},
	};
	int fd;
	int ret = 0;

	fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
	if (fd < 0) {
		perror("open /dev/uinput");
		return 1;
	}

	if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
	    ioctl(fd, UI_SET_KEYBIT, KEY_WAKEUP) < 0 ||
	    ioctl(fd, UI_DEV_SETUP, &setup) < 0 ||
	    ioctl(fd, UI_DEV_CREATE) < 0) {
		perror("uinput setup");
		return 1;
	}

	usleep(100000);
	if (emit(fd, EV_KEY, KEY_WAKEUP, 1) < 0 ||
	    emit(fd, EV_SYN, SYN_REPORT, 0) < 0) {
		perror("write uinput");
		ret = 1;
	} else {
		usleep(50000);
		if (emit(fd, EV_KEY, KEY_WAKEUP, 0) < 0 ||
		    emit(fd, EV_SYN, SYN_REPORT, 0) < 0) {
			perror("write uinput");
			ret = 1;
		}
	}
	usleep(100000);

	ioctl(fd, UI_DEV_DESTROY);
	close(fd);
	return ret;
}
