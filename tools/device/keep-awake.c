// SPDX-License-Identifier: GPL-2.0
/*
 * 创建虚拟鼠标并周期发送成对的相对位移，重置合成器的空闲计时。
 *
 * 首版以 KEY_WAKEUP 唤醒，在 POWERDEVIL 下无法重置空闲计时，屏幕仍在
 * 约 1 分钟后关闭。相对位移成对发送，指针净位移为零。
 */
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <signal.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>

static volatile sig_atomic_t running = 1;
/* uinput 写入失败后退出，由调用方决定是否重新启动 */
static int failed;

static void stop(int sig)
{
	(void)sig;
	running = 0;
}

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
		.name = "loaf-keep-awake",
		.id = {
			.bustype = BUS_VIRTUAL,
			.vendor = 0x1,
			.product = 0x2,
		},
	};
	int fd;

	fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
	if (fd < 0) {
		perror("open /dev/uinput");
		return 1;
	}

	if (ioctl(fd, UI_SET_EVBIT, EV_REL) < 0 ||
	    ioctl(fd, UI_SET_RELBIT, REL_X) < 0 ||
	    ioctl(fd, UI_DEV_SETUP, &setup) < 0 ||
	    ioctl(fd, UI_DEV_CREATE) < 0) {
		perror("uinput setup");
		return 1;
	}

	signal(SIGTERM, stop);
	signal(SIGINT, stop);
	usleep(100000);

	while (running) {
		if (emit(fd, EV_REL, REL_X, 1) < 0 ||
		    emit(fd, EV_SYN, SYN_REPORT, 0) < 0) {
			perror("write uinput");
			failed = 1;
			break;
		}
		usleep(100000);
		if (emit(fd, EV_REL, REL_X, -1) < 0 ||
		    emit(fd, EV_SYN, SYN_REPORT, 0) < 0) {
			perror("write uinput");
			failed = 1;
			break;
		}

		for (int i = 0; i < 100 && running; i++)
			usleep(100000);
	}

	ioctl(fd, UI_DEV_DESTROY);
	close(fd);
	return failed ? 1 : 0;
}
