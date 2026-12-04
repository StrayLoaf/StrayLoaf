/*
 * evinject：用 /dev/uinput 建一个虚拟多点触摸屏，注入一段协议 B 序列。
 *
 * 目的只有一个：让 evreader 的解析、slot 跟踪与时间戳能对着真实的内核输入链路
 * 验证。注入经由 uinput -> evdev，与物理触摸屏走同一套 input core 代码，
 * 只是坐标与压力是预先写定的值，便于逐项核对 CSV。
 *
 * 序列（时间步长 4 ms，模仿 240 Hz 上报）：
 *   帧 1  单指按下，slot 0，tracking 100
 *   帧 2  单指移动 slot 0
 *   帧 3  第二指按下，slot 1，tracking 101
 *   帧 4  两指同时移动，一帧内更新两个 slot
 *   帧 5  抬起 slot 1
 *   帧 6  抬起 slot 0
 */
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

/* 与设备触摸屏一致的量程，CSV 里的数值因此和 event5 的读数同一单位 */
#define X_MIN 0
#define X_MAX 20479
#define Y_MIN 0
#define Y_MAX 12799
#define PRESSURE_MAX 255
#define TOUCH_MAX 2040
#define ORIENTATION_MAX 1571

#define SLOTS 10
#define STEP_US 4000

static int g_fd = -1;

static void die(const char *what) {
    fprintf(stderr, "%s：%s\n", what, strerror(errno));
    exit(1);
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

static void emit(int type, int code, int value) {
    struct input_event ev;
    memset(&ev, 0, sizeof ev);
    /* uinput 会用内核当前时间覆盖这里的值，填上只为避免未初始化字段 */
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    ev.time.tv_sec = now.tv_sec;
    ev.time.tv_usec = now.tv_nsec / 1000;
    ev.type = (uint16_t)type;
    ev.code = (uint16_t)code;
    ev.value = value;
    if (write(g_fd, &ev, sizeof ev) != (ssize_t)sizeof ev) {
        die("write");
    }
}

static void sync_report(void) {
    emit(EV_SYN, SYN_REPORT, 0);
}

static void slot(int index) {
    emit(EV_ABS, ABS_MT_SLOT, index);
}

static void step(void) {
    usleep(STEP_US);
}

/* 等内核把 input 节点挂到 sysfs，最长 3 秒 */
static bool wait_node(const char *name, char *path, size_t path_len) {
    for (int i = 0; i < 60; i++) {
        for (int n = 0; n < 32; n++) {
            char candidate[64];
            snprintf(candidate, sizeof candidate, "/dev/input/event%d", n);
            int fd = open(candidate, O_RDONLY | O_CLOEXEC);
            if (fd < 0) {
                continue;
            }
            char got[128] = "";
            bool ok = ioctl(fd, EVIOCGNAME(sizeof got - 1), got) >= 0 && strcmp(got, name) == 0;
            close(fd);
            if (ok) {
                snprintf(path, path_len, "%s", candidate);
                return true;
            }
        }
        usleep(50 * 1000);
    }
    return false;
}

int main(int argc, char **argv) {
    const char *name = "loaf-test-touch";
    int attach_ms = 1500;
    int repeat = 1;

    int opt;
    while ((opt = getopt(argc, argv, "n:a:c:h")) != -1) {
        switch (opt) {
        case 'n':
            name = optarg;
            break;
        case 'a':
            attach_ms = atoi(optarg);
            break;
        case 'c':
            repeat = atoi(optarg);
            break;
        case 'h':
        default:
            fprintf(stderr, "用法：evinject [-n 设备名] [-a 建节点后等待毫秒数] [-c 重复次数]\n");
            return opt == 'h' ? 0 : 2;
        }
    }
    if (repeat < 1) {
        fprintf(stderr, "-c 需要正整数\n");
        return 2;
    }

    g_fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (g_fd < 0) {
        die("打不开 /dev/uinput");
    }
    if (ioctl(g_fd, UI_SET_EVBIT, EV_ABS) < 0 || ioctl(g_fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(g_fd, UI_SET_EVBIT, EV_SYN) < 0) {
        die("UI_SET_EVBIT");
    }
    if (ioctl(g_fd, UI_SET_KEYBIT, BTN_TOUCH) < 0) {
        die("UI_SET_KEYBIT");
    }
    if (ioctl(g_fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT) < 0) {
        die("UI_SET_PROPBIT");
    }
    set_abs(ABS_X, X_MIN, X_MAX);
    set_abs(ABS_Y, Y_MIN, Y_MAX);
    set_abs(ABS_PRESSURE, 0, PRESSURE_MAX);
    set_abs(ABS_MT_SLOT, 0, SLOTS - 1);
    set_abs(ABS_MT_TRACKING_ID, 0, 65535);
    set_abs(ABS_MT_POSITION_X, X_MIN, X_MAX);
    set_abs(ABS_MT_POSITION_Y, Y_MIN, Y_MAX);
    set_abs(ABS_MT_PRESSURE, 0, PRESSURE_MAX);
    set_abs(ABS_MT_TOUCH_MAJOR, 0, TOUCH_MAX);
    set_abs(ABS_MT_TOUCH_MINOR, 0, TOUCH_MAX);
    set_abs(ABS_MT_ORIENTATION, -ORIENTATION_MAX, ORIENTATION_MAX);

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

    char path[64] = "";
    if (!wait_node(name, path, sizeof path)) {
        fprintf(stderr, "uinput 节点没有出现：%s\n", name);
        return 1;
    }
    printf("node %s\n", path);
    fflush(stdout);

    /* 给读取端留出打开节点的时间，否则按下瞬间的样本会被漏掉 */
    usleep((useconds_t)attach_ms * 1000);

    /* 重复注入时序号递增，让读取端把每一轮当成新的按下 */
    for (int round = 0; round < repeat; round++) {
        int id0 = 100 + round * 2;
        int id1 = 101 + round * 2;

        /* 帧 1：slot 0 按下 */
        slot(0);
        emit(EV_ABS, ABS_MT_TRACKING_ID, id0);
        emit(EV_ABS, ABS_MT_POSITION_X, 1000);
        emit(EV_ABS, ABS_MT_POSITION_Y, 2000);
        emit(EV_ABS, ABS_MT_PRESSURE, 77);
        emit(EV_ABS, ABS_MT_TOUCH_MAJOR, 300);
        emit(EV_ABS, ABS_MT_TOUCH_MINOR, 200);
        emit(EV_ABS, ABS_MT_ORIENTATION, 500);
        emit(EV_KEY, BTN_TOUCH, 1);
        sync_report();
        step();

        /* 帧 2：slot 0 移动 */
        slot(0);
        emit(EV_ABS, ABS_MT_POSITION_X, 1010);
        emit(EV_ABS, ABS_MT_POSITION_Y, 2030);
        emit(EV_ABS, ABS_MT_PRESSURE, 80);
        sync_report();
        step();

        /* 帧 3：slot 1 按下 */
        slot(1);
        emit(EV_ABS, ABS_MT_TRACKING_ID, id1);
        emit(EV_ABS, ABS_MT_POSITION_X, 3000);
        emit(EV_ABS, ABS_MT_POSITION_Y, 4000);
        emit(EV_ABS, ABS_MT_PRESSURE, 55);
        emit(EV_ABS, ABS_MT_TOUCH_MAJOR, 410);
        emit(EV_ABS, ABS_MT_TOUCH_MINOR, 310);
        emit(EV_ABS, ABS_MT_ORIENTATION, -250);
        sync_report();
        step();

        /* 帧 4：一帧内更新两个 slot，验证 fresh 标记与合并 */
        slot(0);
        emit(EV_ABS, ABS_MT_POSITION_X, 1020);
        emit(EV_ABS, ABS_MT_POSITION_Y, 2060);
        slot(1);
        emit(EV_ABS, ABS_MT_POSITION_X, 3010);
        emit(EV_ABS, ABS_MT_POSITION_Y, 4040);
        sync_report();
        step();

        /* 帧 5：抬起 slot 1 */
        slot(1);
        emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
        sync_report();
        step();

        /* 帧 6：抬起 slot 0 */
        slot(0);
        emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
        emit(EV_KEY, BTN_TOUCH, 0);
        sync_report();
    }

    usleep(100 * 1000);
    if (ioctl(g_fd, UI_DEV_DESTROY) < 0) {
        die("UI_DEV_DESTROY");
    }
    close(g_fd);
    printf("done\n");
    return 0;
}
