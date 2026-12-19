// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * peninject：用 /dev/uinput 建立虚拟单点手写笔，注入悬停、压力与橡皮序列。
 * 用于验证手写笔测试应用的 MotionEvent 采集链路；数据为预先写定的固定值，
 * 不代表物理笔的噪声水平。
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define X_MAX 20479
#define Y_MAX 12799
#define PRESSURE_MAX 4095

static int g_fd = -1;

static void die(const char *what) {
    fprintf(stderr, "%s：%s\n", what, strerror(errno));
    exit(1);
}

static void emit(int type, int code, int value) {
    struct input_event ev;
    memset(&ev, 0, sizeof ev);
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    ev.time.tv_sec = now.tv_sec;
    ev.time.tv_usec = now.tv_nsec / 1000;
    ev.type = (uint16_t)type;
    ev.code = (uint16_t)code;
    ev.value = value;
    if (write(g_fd, &ev, sizeof ev) != (ssize_t)sizeof ev) {
        die("写入 uinput");
    }
}

static void sync_report(void) {
    emit(EV_SYN, SYN_REPORT, 0);
}

static void step_ms(int ms) {
    usleep((useconds_t)ms * 1000);
}

static void set_abs(int code, int min, int max) {
    struct uinput_abs_setup setup;
    memset(&setup, 0, sizeof setup);
    setup.code = (uint16_t)code;
    setup.absinfo.minimum = min;
    setup.absinfo.maximum = max;
    if (ioctl(g_fd, UI_ABS_SETUP, &setup) < 0) {
        die("UI_ABS_SETUP");
    }
}

static void pen_state(int x, int y, int pressure, bool tool, bool touch, bool rubber) {
    emit(EV_ABS, ABS_X, x);
    emit(EV_ABS, ABS_Y, y);
    emit(EV_ABS, ABS_PRESSURE, pressure);
    emit(EV_KEY, BTN_TOOL_PEN, tool ? 1 : 0);
    emit(EV_KEY, BTN_TOOL_RUBBER, rubber ? 1 : 0);
    emit(EV_KEY, BTN_TOUCH, touch ? 1 : 0);
    sync_report();
}

int main(int argc, char **argv) {
    const char *name = "PenTest Virtual Stylus";
    int attach_ms = 2000;

    int opt;
    while ((opt = getopt(argc, argv, "n:a:h")) != -1) {
        switch (opt) {
            case 'n':
                name = optarg;
                break;
            case 'a':
                attach_ms = atoi(optarg);
                break;
            case 'h':
            default:
                fprintf(stderr, "用法：peninject [-n 设备名] [-a 建节点后等待毫秒数]\n");
                return opt == 'h' ? 0 : 2;
        }
    }

    g_fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (g_fd < 0) {
        die("打不开 /dev/uinput");
    }
    if (ioctl(g_fd, UI_SET_EVBIT, EV_ABS) < 0 || ioctl(g_fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(g_fd, UI_SET_EVBIT, EV_SYN) < 0) {
        die("UI_SET_EVBIT");
    }
    if (ioctl(g_fd, UI_SET_KEYBIT, BTN_TOUCH) < 0 ||
        ioctl(g_fd, UI_SET_KEYBIT, BTN_TOOL_PEN) < 0 ||
        ioctl(g_fd, UI_SET_KEYBIT, BTN_TOOL_RUBBER) < 0 ||
        ioctl(g_fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT) < 0) {
        die("UI_SET_PROPBIT");
    }
    set_abs(ABS_X, 0, X_MAX);
    set_abs(ABS_Y, 0, Y_MAX);
    set_abs(ABS_PRESSURE, 0, PRESSURE_MAX);

    struct uinput_setup setup;
    memset(&setup, 0, sizeof setup);
    snprintf(setup.name, sizeof setup.name, "%s", name);
    setup.id.bustype = BUS_VIRTUAL;
    setup.id.vendor = 0x1;
    setup.id.product = 0x1;
    setup.id.version = 1;
    if (ioctl(g_fd, UI_DEV_SETUP, &setup) < 0) {
        die("UI_DEV_SETUP");
    }
    if (ioctl(g_fd, UI_DEV_CREATE) < 0) {
        die("UI_DEV_CREATE");
    }

    step_ms(attach_ms);

    /* 悬停进入与移动：BTN_TOUCH 为 0，只有 BTN_TOOL_PEN 与坐标 */
    pen_state(10000, 6000, 0, true, false, false);
    for (int i = 1; i <= 12; i++) {
        step_ms(8);
        pen_state(10000 + i * 8, 6000 + i * 4, 0, true, false, false);
    }

    /* 笔尖接触：压力递增，附加固定 ±8 原始单位的坐标扰动 */
    for (int i = 0; i < 30; i++) {
        step_ms(8);
        int jx = (i % 2 == 0) ? -8 : 8;
        int jy = (i % 3 == 0) ? 8 : 0;
        int pressure = 410 + i * 120;
        pen_state(10600 + i * 24 + jx, 6400 + i * 8 + jy, pressure, true, true, false);
    }

    step_ms(8);
    pen_state(10600 + 29 * 24, 6400 + 29 * 8, 0, true, false, false);
    step_ms(60);
    pen_state(10000, 6000, 0, false, false, false);
    step_ms(80);

    /* 橡皮：BTN_TOOL_RUBBER 置位并接触 */
    for (int i = 0; i < 10; i++) {
        step_ms(8);
        pen_state(12000 + i * 16, 9000 + i * 8, 1500, true, true, true);
    }
    step_ms(8);
    pen_state(12000 + 9 * 16, 9000 + 9 * 8, 0, false, false, false);
    step_ms(200);

    close(g_fd);
    g_fd = -1;
    return 0;
}
