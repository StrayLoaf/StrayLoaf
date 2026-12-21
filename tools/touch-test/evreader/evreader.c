#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define MAX_SLOTS 64
#define DEV_DIR "/dev/input"

static volatile sig_atomic_t g_stop;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static long long now_us(clockid_t clk) {
    struct timespec ts;
    clock_gettime(clk, &ts);
    return (long long)ts.tv_sec * 1000000LL + (long long)ts.tv_nsec / 1000;
}


static const char *ev_type_name(int type) {
    switch (type) {
    case EV_SYN:
        return "EV_SYN";
    case EV_KEY:
        return "EV_KEY";
    case EV_ABS:
        return "EV_ABS";
    case EV_REL:
        return "EV_REL";
    case EV_MSC:
        return "EV_MSC";
    case EV_SW:
        return "EV_SW";
    default:
        return NULL;
    }
}

static const char *abs_name(int code) {
    switch (code) {
    case ABS_X:
        return "ABS_X";
    case ABS_Y:
        return "ABS_Y";
    case ABS_PRESSURE:
        return "ABS_PRESSURE";
    case ABS_DISTANCE:
        return "ABS_DISTANCE";
    case ABS_TILT_X:
        return "ABS_TILT_X";
    case ABS_TILT_Y:
        return "ABS_TILT_Y";
    case ABS_TOOL_WIDTH:
        return "ABS_TOOL_WIDTH";
    case ABS_MT_SLOT:
        return "ABS_MT_SLOT";
    case ABS_MT_TOUCH_MAJOR:
        return "ABS_MT_TOUCH_MAJOR";
    case ABS_MT_TOUCH_MINOR:
        return "ABS_MT_TOUCH_MINOR";
    case ABS_MT_WIDTH_MAJOR:
        return "ABS_MT_WIDTH_MAJOR";
    case ABS_MT_WIDTH_MINOR:
        return "ABS_MT_WIDTH_MINOR";
    case ABS_MT_ORIENTATION:
        return "ABS_MT_ORIENTATION";
    case ABS_MT_POSITION_X:
        return "ABS_MT_POSITION_X";
    case ABS_MT_POSITION_Y:
        return "ABS_MT_POSITION_Y";
    case ABS_MT_TOOL_TYPE:
        return "ABS_MT_TOOL_TYPE";
    case ABS_MT_TRACKING_ID:
        return "ABS_MT_TRACKING_ID";
    case ABS_MT_PRESSURE:
        return "ABS_MT_PRESSURE";
    default:
        return NULL;
    }
}

static const char *code_name(int type, int code) {
    if (type == EV_SYN) {
        switch (code) {
        case SYN_REPORT:
            return "SYN_REPORT";
        case SYN_CONFIG:
            return "SYN_CONFIG";
        case SYN_DROPPED:
            return "SYN_DROPPED";
        case SYN_MT_REPORT:
            return "SYN_MT_REPORT";
        default:
            return NULL;
        }
    }
    if (type == EV_KEY) {
        switch (code) {
        case BTN_TOUCH:
            return "BTN_TOUCH";
        case BTN_TOOL_FINGER:
            return "BTN_TOOL_FINGER";
        case BTN_TOOL_PEN:
            return "BTN_TOOL_PEN";
        case BTN_TOOL_RUBBER:
            return "BTN_TOOL_RUBBER";
        case BTN_STYLUS:
            return "BTN_STYLUS";
        case BTN_STYLUS2:
            return "BTN_STYLUS2";
        default:
            return NULL;
        }
    }
    if (type == EV_ABS) {
        return abs_name(code);
    }
    return NULL;
}


#define ABS_BITS_WORDS ((ABS_MAX / (8 * sizeof(unsigned long))) + 1)

static bool has_axis(const unsigned long *bits, int code) {
    return (bits[(size_t)code / (8 * sizeof(unsigned long))] &
            (1UL << ((size_t)code % (8 * sizeof(unsigned long))))) != 0;
}

struct device {
    char path[64];
    char name[128];
    int index;
};

static bool read_name(int fd, char *buf, size_t len) {
    if (ioctl(fd, EVIOCGNAME(len - 1), buf) < 0) {
        return false;
    }
    buf[len - 1] = '\0';
    return true;
}

static int compare_index(const void *a, const void *b) {
    const struct device *x = a;
    const struct device *y = b;
    return x->index - y->index;
}

static int scan_devices(struct device *out, int max, const char *match) {
    DIR *dir = opendir(DEV_DIR);
    if (dir == NULL) {
        fprintf(stderr, "打不开 %s：%s\n", DEV_DIR, strerror(errno));
        return -1;
    }
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && count < max) {
        if (strncmp(ent->d_name, "event", 5) != 0) {
            continue;
        }
        char path[64];
        snprintf(path, sizeof path, DEV_DIR "/%s", ent->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        char name[128] = "";
        bool ok = read_name(fd, name, sizeof name);
        close(fd);
        if (!ok) {
            continue;
        }
        if (match != NULL && strstr(name, match) == NULL) {
            continue;
        }
        struct device *d = &out[count++];
        snprintf(d->path, sizeof d->path, "%s", path);
        snprintf(d->name, sizeof d->name, "%s", name);
        d->index = atoi(ent->d_name + 5);
    }
    closedir(dir);
    qsort(out, (size_t)count, sizeof *out, compare_index);
    return count;
}

static int open_by_match(const char *match, int wait_secs, char *path, size_t path_len,
                         char *name, size_t name_len) {
    long long deadline = now_us(CLOCK_MONOTONIC) + (long long)wait_secs * 1000000LL;
    for (;;) {
        struct device found[32];
        int n = scan_devices(found, 32, match);
        if (n < 0) {
            return -1;
        }
        if (n > 0) {
            snprintf(path, path_len, "%s", found[0].path);
            snprintf(name, name_len, "%s", found[0].name);
            int fd = open(path, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                return fd;
            }
        }
        if (wait_secs <= 0 || now_us(CLOCK_MONOTONIC) >= deadline) {
            fprintf(stderr, "找不到名字含 \"%s\" 的输入设备\n", match);
            return -1;
        }
        usleep(100 * 1000);
    }
}

static int open_path(const char *dev, int wait_secs, char *name, size_t name_len) {
    long long deadline = now_us(CLOCK_MONOTONIC) + (long long)wait_secs * 1000000LL;
    for (;;) {
        int fd = open(dev, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            if (!read_name(fd, name, name_len)) {
                snprintf(name, name_len, "?");
            }
            return fd;
        }
        if (wait_secs <= 0 || now_us(CLOCK_MONOTONIC) >= deadline) {
            fprintf(stderr, "打不开 %s：%s\n", dev, strerror(errno));
            return -1;
        }
        usleep(100 * 1000);
    }
}

static int list_devices(void) {
    struct device found[32];
    int n = scan_devices(found, 32, NULL);
    if (n < 0) {
        return 1;
    }
    for (int i = 0; i < n; i++) {
        unsigned long abs_bits[ABS_BITS_WORDS] = {0};
        int fd = open(found[i].path, O_RDONLY | O_CLOEXEC);
        bool mt = false;
        if (fd >= 0) {
            if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs_bits), abs_bits) >= 0) {
                mt = has_axis(abs_bits, ABS_MT_POSITION_X);
            }
            close(fd);
        }
        printf("%s\t%s%s\n", found[i].path, found[i].name, mt ? "\t[多指]" : "");
    }
    return 0;
}


typedef struct {
    bool down;
    bool fresh;
    int tracking_id;
    int x, y, pressure, touch_major, touch_minor, orientation;
} slot_t;

typedef struct {
    FILE *out;
    bool mt;
    slot_t slot[MAX_SLOTS];
    int cur_slot;
    int btn_touch;
    int tool;
    long long prev_t;
    long long mono_offset;
    unsigned long long rows;
    unsigned long long reports;
} reader_t;

static void write_axis_range(FILE *out, int fd, int code) {
    struct input_absinfo info;
    if (ioctl(fd, EVIOCGABS(code), &info) < 0) {
        return;
    }
    const char *nm = abs_name(code);
    fprintf(out, "# range %d %s %d %d %d\n", code, nm ? nm : "?", info.minimum, info.maximum,
            info.resolution);
}

static void write_header(reader_t *r, int fd, const unsigned long *abs_bits, const char *path,
                         const char *name) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    char stamp[32];
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tm);

    fprintf(r->out, "# evreader CSV v1\n");
    fprintf(r->out, "# device %s \"%s\"\n", path, name);
    fprintf(r->out, "# started %s.%03ld\n", stamp, ts.tv_nsec / 1000000);
    fprintf(r->out, "# clock t_us=CLOCK_REALTIME mono_us=CLOCK_MONOTONIC offset_us=%lld\n",
            r->mono_offset);
    fprintf(r->out, "# protocol %s\n", r->mt ? "MT-B" : "single-touch");

    static const int axes[] = {ABS_X,          ABS_Y,         ABS_PRESSURE,
                               ABS_MT_SLOT,    ABS_MT_TRACKING_ID, ABS_MT_POSITION_X,
                               ABS_MT_POSITION_Y, ABS_MT_PRESSURE, ABS_MT_TOUCH_MAJOR,
                               ABS_MT_TOUCH_MINOR, ABS_MT_ORIENTATION};
    for (size_t i = 0; i < sizeof axes / sizeof axes[0]; i++) {
        if (has_axis(abs_bits, axes[i])) {
            write_axis_range(r->out, fd, axes[i]);
        }
    }
    fprintf(r->out,
            "# columns t_us,mono_us,lat_us,dt_us,slot,pointers,tracking_id,x,y,pressure,"
            "touch_major,touch_minor,orientation,btn_touch,tool,fresh\n");
}

static void emit_report(reader_t *r, long long t_us, long long mono_us) {
    int pointers = 0;
    bool any = false;
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (r->slot[i].down) {
            pointers++;
        }
        if (r->slot[i].down || r->slot[i].fresh) {
            any = true;
        }
    }
    if (!any) {
        return;
    }

    long long ev_mono = t_us - r->mono_offset;
    long long lat = mono_us - ev_mono;
    long long dt = r->prev_t != 0 ? t_us - r->prev_t : 0;

    for (int i = 0; i < MAX_SLOTS; i++) {
        slot_t *s = &r->slot[i];
        if (!s->down && !s->fresh) {
            continue;
        }
        fprintf(r->out, "%lld,%lld,%lld,%lld,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n", t_us, mono_us,
                lat, dt, i, pointers, s->tracking_id, s->x, s->y, s->pressure, s->touch_major,
                s->touch_minor, s->orientation, r->btn_touch, r->tool, s->fresh ? 1 : 0);
        r->rows++;
        s->fresh = false;
    }
    r->reports++;
    r->prev_t = t_us;
}

static void handle_abs(reader_t *r, const struct input_event *ev) {
    slot_t *s = &r->slot[r->cur_slot];
    switch (ev->code) {
    case ABS_MT_SLOT:
        r->cur_slot = ev->value < 0 ? 0 : (ev->value >= MAX_SLOTS ? MAX_SLOTS - 1 : ev->value);
        return;
    case ABS_MT_TRACKING_ID:
        s->tracking_id = ev->value;
        s->down = ev->value >= 0;
        s->fresh = true;
        return;
    case ABS_MT_POSITION_X:
        s->x = ev->value;
        break;
    case ABS_MT_POSITION_Y:
        s->y = ev->value;
        break;
    case ABS_MT_PRESSURE:
        s->pressure = ev->value;
        break;
    case ABS_MT_TOUCH_MAJOR:
        s->touch_major = ev->value;
        break;
    case ABS_MT_TOUCH_MINOR:
        s->touch_minor = ev->value;
        break;
    case ABS_MT_ORIENTATION:
        s->orientation = ev->value;
        break;
    case ABS_PRESSURE:
        s->pressure = ev->value;
        break;
    case ABS_TILT_X:
    case ABS_TILT_Y:
    case ABS_MT_WIDTH_MAJOR:
    case ABS_MT_WIDTH_MINOR:
    case ABS_MT_TOOL_TYPE:
        return;
    default:
        return;
    }
    s->fresh = true;
}

static void handle_single_abs(reader_t *r, const struct input_event *ev) {
    slot_t *s = &r->slot[0];
    switch (ev->code) {
    case ABS_X:
        s->x = ev->value;
        break;
    case ABS_Y:
        s->y = ev->value;
        break;
    case ABS_PRESSURE:
        s->pressure = ev->value;
        break;
    case ABS_TOOL_WIDTH:
        s->touch_major = ev->value;
        break;
    default:
        return;
    }
    s->fresh = true;
}

static void handle_event(reader_t *r, const struct input_event *ev, bool raw) {
    long long t_us = (long long)ev->time.tv_sec * 1000000LL + (long long)ev->time.tv_usec;
    long long mono_us = now_us(CLOCK_MONOTONIC);

    if (raw) {
        const char *type_nm = ev_type_name(ev->type);
        const char *code_nm = code_name(ev->type, ev->code);
        fprintf(r->out, "%lld %lld %d %s %d %s %d\n", t_us, mono_us, ev->type,
                type_nm ? type_nm : "-", ev->code, code_nm ? code_nm : "-", ev->value);
        fflush(r->out);
        return;
    }

    switch (ev->type) {
    case EV_SYN:
        if (ev->code == SYN_REPORT) {
            emit_report(r, t_us, mono_us);
            fflush(r->out);
        }
        return;
    case EV_KEY:
        if (ev->code == BTN_TOUCH) {
            r->btn_touch = ev->value;
            if (!r->mt) {
                slot_t *s = &r->slot[0];
                s->down = ev->value != 0;
                s->fresh = true;
                if (!ev->value) {
                    s->tracking_id = -1;
                }
            }
        } else if (ev->code == BTN_TOOL_RUBBER) {
            r->tool = ev->value ? 3 : 1;
        } else if (ev->code == BTN_TOOL_PEN || ev->code == BTN_DIGI) {
            r->tool = ev->value ? 2 : 1;
        }
        return;
    case EV_ABS:
        if (r->mt) {
            handle_abs(r, ev);
        } else {
            handle_single_abs(r, ev);
        }
        return;
    default:
        return;
    }
}


int main(int argc, char **argv) {
    const char *match = NULL;
    const char *dev_path = NULL;
    const char *out_path = NULL;
    bool raw = false;
    int wait_secs = 0;
    int duration = 0;

    int opt;
    while ((opt = getopt(argc, argv, "ln:o:p:rd:W:h")) != -1) {
        switch (opt) {
        case 'l':
            return list_devices();
        case 'n':
            match = optarg;
            break;
        case 'p':
            dev_path = optarg;
            break;
        case 'o':
            out_path = optarg;
            break;
        case 'r':
            raw = true;
            break;
        case 'd':
            duration = atoi(optarg);
            break;
        case 'W':
            wait_secs = atoi(optarg);
            break;
        case 'h':
        default:
            fprintf(stderr,
                    "用法：evreader [-l] [-p 设备] [-n 名字子串] [-W 等待秒数] [-d 采集秒数] "
                    "[-o 文件] [-r]\n"
                    "  -l  列出 /dev/input 下的输入设备\n"
                    "  -p  直接指定设备节点，例如 /dev/input/event5\n"
                    "  -n  按 EVIOCGNAME 的子串选设备，配合 -W 等待热插拔或虚拟设备\n"
                    "  -d  采集指定秒数后停止，0 为不限\n"
                    "  -o  写文件，默认标准输出\n"
                    "  -r  原始模式，逐条打印 type/code/value\n");
            return opt == 'h' ? 0 : 2;
        }
    }
    if (optind < argc && dev_path == NULL && match == NULL) {
        dev_path = argv[optind];
    }

    char name[128] = "";
    char path[64] = "";
    int fd;
    if (dev_path != NULL) {
        snprintf(path, sizeof path, "%s", dev_path);
        fd = open_path(dev_path, wait_secs, name, sizeof name);
    } else if (match != NULL) {
        fd = open_by_match(match, wait_secs, path, sizeof path, name, sizeof name);
    } else {
        fprintf(stderr, "需要 -p 设备路径或 -n 名字子串，用 -l 查看可用设备\n");
        return 2;
    }
    if (fd < 0) {
        return 1;
    }

    unsigned long abs_bits[ABS_BITS_WORDS] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs_bits), abs_bits) < 0) {
        fprintf(stderr, "读不到 %s 的轴能力：%s\n", path, strerror(errno));
        return 1;
    }
    bool has_mt = has_axis(abs_bits, ABS_MT_POSITION_X);
    bool has_mt_slot = has_axis(abs_bits, ABS_MT_SLOT);

    if (has_mt && !has_mt_slot) {
        fprintf(stderr, "设备 \"%s\" 使用 MT 协议 A（无 ABS_MT_SLOT），本工具只解析协议 B\n",
                name);
        return 3;
    }

    reader_t r;
    memset(&r, 0, sizeof r);
    r.mt = has_mt;
    r.tool = 1;
    for (int i = 0; i < MAX_SLOTS; i++) {
        r.slot[i].tracking_id = -1;
    }
    r.mono_offset = now_us(CLOCK_REALTIME) - now_us(CLOCK_MONOTONIC);
    r.out = stdout;
    if (out_path != NULL) {
        r.out = fopen(out_path, "w");
        if (r.out == NULL) {
            fprintf(stderr, "写不开 %s：%s\n", out_path, strerror(errno));
            return 1;
        }
    }
    setvbuf(r.out, NULL, _IOFBF, 256 * 1024);

    if (!raw) {
        write_header(&r, fd, abs_bits, path, name);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    long long deadline = duration > 0 ? now_us(CLOCK_MONOTONIC) + (long long)duration * 1000000LL : 0;
    unsigned char buf[sizeof(struct input_event) * 64];
    size_t fill = 0;
    int status = 0;

    while (!g_stop) {
        if (deadline != 0 && now_us(CLOCK_MONOTONIC) >= deadline) {
            break;
        }
        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        int ready = poll(&pfd, 1, 200);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "poll 失败：%s\n", strerror(errno));
            status = 1;
            break;
        }
        if (ready == 0) {
            continue;
        }
        if ((pfd.revents & POLLIN) == 0) {
            break;
        }

        ssize_t got = read(fd, buf + fill, sizeof buf - fill);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == ENODEV) {
                break;
            }
            fprintf(stderr, "read 失败：%s\n", strerror(errno));
            status = 1;
            break;
        }
        if (got == 0) {
            break;
        }
        fill += (size_t)got;

        size_t consumed = 0;
        while (fill - consumed >= sizeof(struct input_event)) {
            struct input_event ev;
            memcpy(&ev, buf + consumed, sizeof ev);
            consumed += sizeof ev;
            handle_event(&r, &ev, raw);
        }
        if (consumed > 0) {
            memmove(buf, buf + consumed, fill - consumed);
            fill -= consumed;
        }
    }

    fprintf(r.out, "# ended %llu reports %llu rows\n", r.reports, r.rows);
    fflush(r.out);
    if (out_path != NULL) {
        fclose(r.out);
    }
    close(fd);
    return status;
}
