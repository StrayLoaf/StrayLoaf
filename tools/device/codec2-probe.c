// SPDX-License-Identifier: GPL-3.0-or-later

#define LOG_TAG "codec2-probe"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#define DEFAULT_TIMEOUT_MS 30000
#define FRAME_INTERVAL_US 33333
#define EXIT_USAGE 2

struct options {
    const char *codec;
    const char *mime;
    const char *preferred;
    const char *input;
    const char *dump;
    int32_t width;
    int32_t height;
    int64_t frames;
    int64_t timeout_ms;
    int64_t feed_delay_ms;
    bool serial;
};

struct access_unit {
    const uint8_t *data;
    size_t size;
};

static void usage(void) {
    fprintf(stderr,
            "用法:\n"
            "  codec2-probe --preferred <MIME>\n"
            "  codec2-probe --codec <名> --input <裸 Annex-B 码流> --width <宽> --height <高>\n"
            "      [--mime <类型>] [--dump <文件>] [--frames <n>] [--timeout <ms>]\n"
            "      [--feed-delay <ms>] [--serial]\n");
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(int64_t ms) {
    struct timespec ts = {.tv_sec = (time_t)(ms / 1000),
                          .tv_nsec = (long)(ms % 1000) * 1000000L};

    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static void check(media_status_t status, const char *what) {
    if (status != AMEDIA_OK) {
        fprintf(stderr, "%s 失败，media_status_t=%d\n", what, (int)status);
        exit(EXIT_FAILURE);
    }
}

static char *codec_name(AMediaCodec *codec) {
    char *name = NULL;
    if (AMediaCodec_getName(codec, &name) != AMEDIA_OK) {
        return NULL;
    }
    return name;
}

static int probe_preferred(const char *mime) {
    AMediaCodec *codec = AMediaCodec_createDecoderByType(mime);
    if (codec == NULL) {
        fprintf(stderr, "%s: 框架没有可用的解码器\n", mime);
        return EXIT_FAILURE;
    }
    char *name = codec_name(codec);
    printf("preferred\t%s\t%s\n", mime, name ? name : "<无名字>");
    free(name);
    AMediaCodec_delete(codec);
    return EXIT_SUCCESS;
}

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        fprintf(stderr, "打开 %s 失败: %s\n", path, strerror(errno));
        exit(EXIT_FAILURE);
    }
    if (fseek(file, 0, SEEK_END) != 0 || (*size = (size_t)ftell(file)) == 0) {
        fprintf(stderr, "%s 读不到长度\n", path);
        exit(EXIT_FAILURE);
    }
    rewind(file);
    uint8_t *data = malloc(*size);
    if (data == NULL) {
        fprintf(stderr, "分配 %zu 字节失败\n", *size);
        exit(EXIT_FAILURE);
    }
    if (fread(data, 1, *size, file) != *size) {
        fprintf(stderr, "读取 %s 失败\n", path);
        exit(EXIT_FAILURE);
    }
    fclose(file);
    return data;
}

static size_t start_code(const uint8_t *data, size_t size) {
    if (size >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1) {
        return 4;
    }
    if (size >= 3 && data[0] == 0 && data[1] == 0 && data[2] == 1) {
        return 3;
    }
    return 0;
}

static bool nal_is_vcl(const uint8_t *nal, size_t size, bool hevc) {
    if (size == 0) {
        return false;
    }
    unsigned type = hevc ? (nal[0] >> 1) & 0x3f : nal[0] & 0x1f;
    return hevc ? type <= 31 : type >= 1 && type <= 5;
}

static bool nal_is_sps(const uint8_t *nal, size_t size, bool hevc) {
    if (size == 0) {
        return false;
    }
    return (hevc ? (nal[0] >> 1) & 0x3f : nal[0] & 0x1f) == (hevc ? 33 : 7);
}

static bool nal_is_pps(const uint8_t *nal, size_t size, bool hevc) {
    if (size == 0) {
        return false;
    }
    return (hevc ? (nal[0] >> 1) & 0x3f : nal[0] & 0x1f) == (hevc ? 34 : 8);
}

static bool nal_starts_picture(const uint8_t *nal, size_t size, bool hevc) {
    if (hevc) {
        return size > 2 && (nal[2] & 0x80) != 0;
    }
    return size > 1 && (nal[1] & 0x80) != 0;
}

static struct access_unit *split_access_units(const uint8_t *data, size_t size, bool hevc,
                                              size_t *count) {
    struct access_unit *units = malloc(sizeof(*units) * (size / 8 + 16));
    if (units == NULL) {
        fprintf(stderr, "分配访问单元表失败\n");
        exit(EXIT_FAILURE);
    }
    *count = 0;
    size_t pos = 0;
    size_t nal_code = 0;
    size_t nal_start = 0;
    size_t cur_start = 0;
    bool have_nal = false;
    bool cur_has_vcl = false;
    bool started = false;

    while (pos + 3 <= size) {
        size_t code = start_code(data + pos, size - pos);
        if (code == 0) {
            ++pos;
            continue;
        }
        if (have_nal) {
            size_t length = pos - nal_start;
            const uint8_t *nal = data + nal_start;
            bool vcl = nal_is_vcl(nal, length, hevc);
            bool boundary = cur_has_vcl &&
                            (!vcl || nal_starts_picture(nal, length, hevc));
            if (boundary) {
                units[*count].data = data + cur_start;
                units[*count].size = nal_code - cur_start;
                ++*count;
                cur_start = nal_code;
                cur_has_vcl = false;
            }
            if (vcl) {
                cur_has_vcl = true;
            }
        } else {
            cur_start = pos;
        }
        nal_code = pos;
        nal_start = pos + code;
        have_nal = true;
        started = true;
        pos = nal_start;
    }
    if (started) {
        size_t length = size - nal_start;
        const uint8_t *nal = data + nal_start;
        bool vcl = nal_is_vcl(nal, length, hevc);
        if (!have_nal) {
            cur_start = nal_code;
            have_nal = true;
        } else if (cur_has_vcl && vcl && nal_starts_picture(nal, length, hevc)) {
            units[*count].data = data + cur_start;
            units[*count].size = nal_code - cur_start;
            ++*count;
            cur_start = nal_code;
            cur_has_vcl = false;
        }
        if (vcl) {
            cur_has_vcl = true;
        }
    }
    if (!have_nal) {
        return units;
    }
    if (!cur_has_vcl && *count > 0) {
        size_t previous = (size_t)(units[*count - 1].data - data);
        units[*count - 1].size = size - previous;
        return units;
    }
    units[*count].data = data + cur_start;
    units[*count].size = size - cur_start;
    ++*count;
    return units;
}

static bool nal_is_sync(const uint8_t *nal, size_t size, bool hevc) {
    if (size == 0) {
        return false;
    }
    unsigned type = hevc ? (nal[0] >> 1) & 0x3f : nal[0] & 0x1f;
    return hevc ? type >= 16 && type <= 23 : type == 5;
}

static bool unit_is_keyframe(const struct access_unit *unit, bool hevc) {
    size_t pos = 0;
    while (pos + 3 <= unit->size) {
        size_t code = start_code(unit->data + pos, unit->size - pos);
        if (code == 0) {
            ++pos;
            continue;
        }
        size_t nal = pos + code;
        if (nal < unit->size && nal_is_sync(unit->data + nal, unit->size - nal, hevc)) {
            return true;
        }
        pos = nal;
    }
    return false;
}

static const uint8_t *find_nal(const uint8_t *data, size_t size, bool hevc, bool want_sps,
                               size_t *length) {
    size_t pos = 0;
    while (pos + 3 <= size) {
        size_t code = start_code(data + pos, size - pos);
        if (code == 0) {
            ++pos;
            continue;
        }
        size_t begin = pos;
        size_t next = begin + code;
        while (next + 3 <= size && start_code(data + next, size - next) == 0) {
            ++next;
        }
        bool match = want_sps ? nal_is_sps(data + begin + code, next - begin - code, hevc)
                              : nal_is_pps(data + begin + code, next - begin - code, hevc);
        if (match) {
            *length = next - begin;
            return data + begin;
        }
        pos = next;
    }
    return NULL;
}

struct geometry {
    int32_t width;
    int32_t height;
    int32_t stride;
    int32_t slice_height;
    int32_t color_format;
};

static void read_geometry(AMediaCodec *codec, struct geometry *g, int32_t width, int32_t height) {
    AMediaFormat *format = AMediaCodec_getOutputFormat(codec);
    if (format == NULL) {
        fprintf(stderr, "读不到输出格式\n");
        exit(EXIT_FAILURE);
    }
    int32_t value = 0;
    g->width = AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_WIDTH, &value) ? value : width;
    g->height = AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_HEIGHT, &value) ? value : height;
    g->stride = AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_STRIDE, &value) ? value : g->width;
    g->slice_height = AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_SLICE_HEIGHT, &value)
                              ? value
                              : g->height;
    g->color_format = AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, &value)
                              ? value
                              : 0;
    printf("输出格式\t%dx%d\tstride=%d\tslice-height=%d\tcolor-format=%d\n", g->width, g->height,
           g->stride, g->slice_height, g->color_format);
    AMediaFormat_delete(format);
}

static void dump_y(const struct geometry *g, const uint8_t *data, size_t size, FILE *out) {
    size_t need = (size_t)g->stride * (size_t)g->height;
    if (size < need) {
        fprintf(stderr, "输出缓冲只有 %zu 字节，不足一个 Y 平面（需要 %zu）\n", size, need);
        exit(EXIT_FAILURE);
    }
    for (int32_t row = 0; row < g->height; ++row) {
        if (fwrite(data + (size_t)row * (size_t)g->stride, 1, (size_t)g->width, out) !=
            (size_t)g->width) {
            fprintf(stderr, "写 Y 平面失败: %s\n", strerror(errno));
            exit(EXIT_FAILURE);
        }
    }
}

static const char *mime_of(const struct options *opt) {
    if (opt->mime != NULL) {
        return opt->mime;
    }
    if (opt->codec != NULL) {
        if (strstr(opt->codec, ".hevc.") != NULL) {
            return "video/hevc";
        }
        if (strstr(opt->codec, ".avc.") != NULL) {
            return "video/avc";
        }
    }
    return NULL;
}

static int decode(const struct options *opt) {
    const char *mime = mime_of(opt);
    if (mime == NULL) {
        fprintf(stderr, "从组件名推不出类型，请用 --mime 指定\n");
        return EXIT_USAGE;
    }
    bool hevc = strcmp(mime, "video/hevc") == 0;

    size_t size = 0;
    uint8_t *data = read_file(opt->input, &size);
    size_t units = 0;
    struct access_unit *unit = split_access_units(data, size, hevc, &units);
    size_t sps_size = 0;
    size_t pps_size = 0;
    const uint8_t *sps = find_nal(data, size, hevc, true, &sps_size);
    const uint8_t *pps = find_nal(data, size, hevc, false, &pps_size);
    if (sps == NULL || pps == NULL) {
        fprintf(stderr, "%s 里没有 SPS 或 PPS\n", opt->input);
        return EXIT_FAILURE;
    }
    printf("码流\t帧=%zu\tSPS=%zu 字节\tPPS=%zu 字节\n", units, sps_size, pps_size);

    AMediaCodec *codec = opt->codec ? AMediaCodec_createCodecByName(opt->codec)
                                    : AMediaCodec_createDecoderByType(mime);
    if (codec == NULL) {
        fprintf(stderr, "%s: 建组件失败，组件没有注册或依赖缺失\n",
                opt->codec ? opt->codec : mime);
        return EXIT_FAILURE;
    }
    char *name = codec_name(codec);
    printf("组件\t%s\n", name ? name : "<无名字>");
    free(name);

    AMediaFormat *format = AMediaFormat_new();
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, mime);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, opt->width);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, opt->height);
    AMediaFormat_setBuffer(format, "csd-0", sps, sps_size);
    AMediaFormat_setBuffer(format, "csd-1", pps, pps_size);

    check(AMediaCodec_configure(codec, format, NULL, NULL, 0), "配置组件");
    check(AMediaCodec_start(codec), "启动组件");

    FILE *dump = NULL;
    if (opt->dump != NULL) {
        dump = fopen(opt->dump, "wb");
        if (dump == NULL) {
            fprintf(stderr, "打开 %s 失败: %s\n", opt->dump, strerror(errno));
            return EXIT_FAILURE;
        }
    }

    struct geometry geometry = {0};
    size_t next = 0;
    bool input_eos = false;
    bool output_eos = false;
    uint8_t *seen = calloc(units, 1);
    if (seen == NULL) {
        fprintf(stderr, "分配时间戳表失败\n");
        return EXIT_FAILURE;
    }
    int64_t decoded = 0;
    int64_t first_pts = -1;
    int64_t last_pts = -1;
    int64_t repeated = 0;
    int64_t reordered = 0;
    int64_t unknown = 0;
    int64_t prev_pts = -1;
    bool timed_out = false;
    int64_t last_feed_ms = 0;
    int64_t deadline = now_ms() + opt->timeout_ms;

    while (!output_eos) {
        if (now_ms() > deadline) {
            fprintf(stderr, "超过 %" PRId64 " ms 仍未收到 EOS，已解 %" PRId64 " 帧\n", opt->timeout_ms,
                    decoded);
            output_eos = true;
            timed_out = true;
            continue;
        }
        bool may_feed = !input_eos && next < units;
        if (may_feed && opt->serial && (int64_t)next > decoded) may_feed = false;
        if (may_feed && opt->feed_delay_ms > 0 && last_feed_ms != 0) {
            int64_t wait = last_feed_ms + opt->feed_delay_ms - now_ms();
            if (wait > 0) sleep_ms(wait);
        }
        if (may_feed) {
            ssize_t index = AMediaCodec_dequeueInputBuffer(codec, 10000);
            if (index >= 0) {
                size_t capacity = 0;
                uint8_t *target = AMediaCodec_getInputBuffer(codec, (size_t)index, &capacity);
                if (target == NULL || capacity < unit[next].size) {
                    fprintf(stderr, "输入缓冲不足：访问单元 %zu 字节，容量 %zu\n", unit[next].size,
                            capacity);
                    return EXIT_FAILURE;
                }
                memcpy(target, unit[next].data, unit[next].size);
                int input_flags =
                        unit_is_keyframe(&unit[next], hevc) ? AMEDIACODEC_BUFFER_FLAG_KEY_FRAME : 0;
                if (AMediaCodec_queueInputBuffer(codec, (size_t)index, 0, unit[next].size,
                                                 (uint64_t)next * FRAME_INTERVAL_US,
                                                 input_flags) != AMEDIA_OK) {
                    fprintf(stderr, "送入第 %zu 帧失败\n", next);
                    output_eos = true;
                }
                printf("送入\t%zu\tpts=%" PRId64 "\n", next, (int64_t)next * FRAME_INTERVAL_US);
                last_feed_ms = now_ms();
                ++next;
            }
        } else if (!input_eos && next >= units) {
            ssize_t index = AMediaCodec_dequeueInputBuffer(codec, 10000);
            if (index >= 0) {
                check(AMediaCodec_queueInputBuffer(codec, (size_t)index, 0, 0, 0,
                                                   AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM),
                      "送 EOS");
                input_eos = true;
            }
        }

        AMediaCodecBufferInfo info;
        ssize_t index = AMediaCodec_dequeueOutputBuffer(codec, &info, 10000);
        if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            read_geometry(codec, &geometry, opt->width, opt->height);
        } else if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
            continue;
        } else if (index < 0) {
            fprintf(stderr, "取输出缓冲失败，返回 %zd\n", index);
            output_eos = true;
            continue;
        } else {
            if (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) {
                AMediaCodec_releaseOutputBuffer(codec, (size_t)index, false);
                continue;
            }
            if (geometry.width <= 0) {
                geometry.width = opt->width;
                geometry.height = opt->height;
                geometry.stride = opt->width;
                geometry.slice_height = opt->height;
            }
            size_t length = 0;
            uint8_t *pixels = AMediaCodec_getOutputBuffer(codec, (size_t)index, &length);
            if (pixels != NULL && length > 0) {
                if (first_pts < 0) {
                    first_pts = info.presentationTimeUs;
                    printf("首帧\tpts=%" PRId64 " us\t%zu 字节\n", info.presentationTimeUs, length);
                }
                last_pts = info.presentationTimeUs;
                printf("输出\t%" PRId64 "\tpts=%" PRId64 "\tflags=0x%x\t字节=%zu\n", decoded,
                       info.presentationTimeUs, info.flags, length);
                if (dump != NULL) {
                    size_t offset = (size_t)info.offset;
                    dump_y(&geometry, pixels + offset,
                           length > offset ? length - offset : 0, dump);
                }
                if (info.presentationTimeUs >= 0 &&
                    info.presentationTimeUs % FRAME_INTERVAL_US == 0 &&
                    (uint64_t)(info.presentationTimeUs / FRAME_INTERVAL_US) < units) {
                    size_t frame = (size_t)(info.presentationTimeUs / FRAME_INTERVAL_US);
                    if (seen[frame]) {
                        ++repeated;
                    } else {
                        seen[frame] = 1;
                    }
                } else {
                    ++unknown;
                }
                if (prev_pts >= 0 && info.presentationTimeUs < prev_pts) ++reordered;
                prev_pts = info.presentationTimeUs;
                ++decoded;
            }
            if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) {
                output_eos = true;
            }
            AMediaCodec_releaseOutputBuffer(codec, (size_t)index, false);
            if (opt->frames > 0 && decoded >= opt->frames) {
                output_eos = true;
            }
        }
    }

    if (dump != NULL) {
        fclose(dump);
    }
    AMediaFormat_delete(format);
    media_status_t stop_status = AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
    free(unit);
    free(data);

    int64_t missing = 0;
    if (opt->frames == 0) {
        for (size_t i = 0; i < next; ++i) {
            if (!seen[i]) {
                ++missing;
            }
        }
    }
    free(seen);
    printf("结果\t帧数=%" PRId64 "\t首帧 pts=%" PRId64 "\t末帧 pts=%" PRId64
           "\t重复=%" PRId64 "\t缺失=%" PRId64 "\t重排=%" PRId64 "\t未知=%" PRId64 "\n",
           decoded, first_pts, last_pts, repeated, missing, reordered, unknown);
    if (stop_status != AMEDIA_OK) {
        fprintf(stderr, "停止组件失败，media_status_t=%d\n", (int)stop_status);
    }
    if (decoded == 0) {
        fprintf(stderr, "没有收到任何解码帧\n");
        return EXIT_FAILURE;
    }
    if (repeated != 0 || missing != 0 || unknown != 0 || timed_out) {
        return EXIT_FAILURE;
    }
    if (opt->frames == 0 && next < units) {
        fprintf(stderr, "只送入 %zu/%zu 帧\n", next, units);
        return EXIT_FAILURE;
    }
    return stop_status == AMEDIA_OK ? EXIT_SUCCESS : EXIT_FAILURE;
}

static const char *arg_value(int argc, char **argv, int *i) {
    if (*i + 1 >= argc) {
        fprintf(stderr, "%s 缺少参数\n", argv[*i]);
        usage();
        exit(EXIT_USAGE);
    }
    return argv[++*i];
}

int main(int argc, char **argv) {
    struct options opt = {0};
    opt.timeout_ms = DEFAULT_TIMEOUT_MS;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--codec") == 0) {
            opt.codec = arg_value(argc, argv, &i);
        } else if (strcmp(argv[i], "--mime") == 0) {
            opt.mime = arg_value(argc, argv, &i);
        } else if (strcmp(argv[i], "--preferred") == 0) {
            opt.preferred = arg_value(argc, argv, &i);
        } else if (strcmp(argv[i], "--input") == 0) {
            opt.input = arg_value(argc, argv, &i);
        } else if (strcmp(argv[i], "--dump") == 0) {
            opt.dump = arg_value(argc, argv, &i);
        } else if (strcmp(argv[i], "--width") == 0) {
            opt.width = (int32_t)strtol(arg_value(argc, argv, &i), NULL, 10);
        } else if (strcmp(argv[i], "--height") == 0) {
            opt.height = (int32_t)strtol(arg_value(argc, argv, &i), NULL, 10);
        } else if (strcmp(argv[i], "--frames") == 0) {
            opt.frames = strtoll(arg_value(argc, argv, &i), NULL, 10);
        } else if (strcmp(argv[i], "--timeout") == 0) {
            opt.timeout_ms = strtoll(arg_value(argc, argv, &i), NULL, 10);
        } else if (strcmp(argv[i], "--feed-delay") == 0) {
            opt.feed_delay_ms = strtoll(arg_value(argc, argv, &i), NULL, 10);
        } else if (strcmp(argv[i], "--serial") == 0) {
            opt.serial = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return EXIT_SUCCESS;
        } else {
            fprintf(stderr, "未知参数: %s\n", argv[i]);
            usage();
            return EXIT_USAGE;
        }
    }

    if (opt.preferred != NULL) {
        return probe_preferred(opt.preferred);
    }
    if (opt.input == NULL || opt.codec == NULL || opt.width <= 0 || opt.height <= 0) {
        usage();
        return EXIT_USAGE;
    }
    return decode(&opt);
}
