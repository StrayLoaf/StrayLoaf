// SPDX-License-Identifier: GPL-3.0-or-later
// Venus 的 Codec2 组件在框架层的验收工具。
//
// venus-drain 直接操作 /dev/video1，验证的是 V4L2 M2M 与固件；这条路看不到
// MediaCodec 一侧是否真的把 Venus 用上。本工具经 NDK 的 MediaCodec 接口
// （libmediandk）走框架的完整链路：按名字建组件、喂一段 Annex-B 码流、收解码帧，
// 最后把 Y 平面落盘，供 venus-compare-nv12.py 与 ffmpeg 的软件解码逐帧比对。
//
// 输入用裸 Annex-B，不用容器：MediaExtractor 一侧在 shell 域里解不了
// /data/local/tmp 与 /sdcard 上的 mp4（extractor 服务跨域读不到这些标签），
// 而码流本来就有，直接按起始码切访问单元更省事，也与 venus-drain 的输入同源。
//
// 两种用法：
//   codec2-probe --preferred video/avc      打印框架为该 MIME 挑中的解码器名
//   codec2-probe --codec c2.v4l2.avc.decoder --input clip.264 \
//       --width 1920 --height 1080 --dump frames.y
//
// 只按名建组件而不解帧时，足以确认 HIDL store 注册、组件实例化与依赖闭包都没问题；
// 解帧成功则进一步确认 gralloc 缓冲、NV12 布局与收尾路径可用。
//
// 构建（NDK，动态链接 libmediandk，直接推到 /data/local/tmp 运行）：
//   $NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang \
//       -O2 -Wall -Wextra tools/device/codec2-probe.c -o codec2-probe -lmediandk -lm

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

// 整轮的超时。真机上一段 60 帧的 1080p 解码应在数百毫秒内结束；卡到 30 秒说明
// 会话没起来或收尾路径挂住，直接报错比无限等更有用。
#define DEFAULT_TIMEOUT_MS 30000
// 一帧的时长（纳秒的 1/1000，即微秒）。只用于让时间戳单调递增，取值按 30 fps。
#define FRAME_INTERVAL_US 33333

struct options {
    const char *codec;     // --codec：组件名，直接按名建
    const char *mime;      // --mime：组件类型，缺省从组件名推
    const char *preferred; // --preferred：MIME，交给框架挑
    const char *input;     // --input：裸 Annex-B 码流
    const char *dump;      // --dump：Y 平面落盘路径
    int32_t width;         // --width：可见宽度
    int32_t height;        // --height：可见高度
    int64_t frames;        // --frames：最多收多少帧，0 表示不限
    int64_t timeout_ms;    // --timeout：整轮截止时间
};

// 一个访问单元（一帧）在码流里的位置。按起始码切，不按 NAL 头切：每个访问单元的
// 首个 NAL 少了 4 字节起始码时，固件扫描会直接跳过它（见 venus-notes 的 SPS 丢帧）。
struct access_unit {
    const uint8_t *data;
    size_t size;
};

static void usage(void) {
    fprintf(stderr,
            "用法:\n"
            "  codec2-probe --preferred <MIME>\n"
            "  codec2-probe --codec <名> --input <裸 Annex-B 码流> --width <宽> --height <高>\n"
            "      [--mime <类型>] [--dump <文件>] [--frames <n>] [--timeout <ms>]\n");
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// 框架侧的错误都带 media_status_t 返回值，统一在这里终止。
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

// 起始码可以是 3 字节或 4 字节，返回其长度。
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

// 按起始码切访问单元：SPS、PPS、SEI 等非 VCL NAL 归到下一帧开头，连续两个 VCL NAL
// 之间切开。每个访问单元都保留起始码。
static struct access_unit *split_access_units(const uint8_t *data, size_t size, bool hevc,
                                              size_t *count) {
    struct access_unit *units = malloc(sizeof(*units) * (size / 8 + 16));
    if (units == NULL) {
        fprintf(stderr, "分配访问单元表失败\n");
        exit(EXIT_FAILURE);
    }
    *count = 0;
    size_t pos = 0;
    size_t nal_code = 0;      // 本 NAL 起始码的位置
    size_t nal_start = 0;     // 起始码之后 NAL 头的位置
    size_t cur_start = 0;     // 当前访问单元的起点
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
            bool vcl = nal_is_vcl(data + nal_start, pos - nal_start, hevc);
            if (vcl && cur_has_vcl) {
                // 两个 VCL 之间切开：当前访问单元到此为止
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
        units[*count].data = data + cur_start;
        units[*count].size = size - cur_start;
        ++*count;
    }
    return units;
}

// 从码流里取第一份 SPS 与 PPS 作为 csd-0 与 csd-1，MediaCodec 靠它解出参数集。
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

// 输出格式变化时记下几何信息：Venus 的捕获缓冲按 16 对齐高度，Y 平面的行长
// （stride）可能大于可见宽度，落盘前要按 stride 逐行裁到可见宽度。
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

// 把一帧的 Y 平面按可见宽度裁好写盘。UV 平面不落：venus-compare-nv12.py 只比 Y，
// 而 Codec2 语义下的 UV 起点跟着 stride 与 slice-height 走，留到需要时再定。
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
        return EXIT_FAILURE;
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

    // 不传 surface：让框架走字节缓冲输出。组件声明的输出分配器只有 gralloc，
    // 走到哪一步由 CCodec 决定，失败时会打印原因，正好当作诊断信息。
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
    int64_t decoded = 0;
    int64_t first_pts = -1;
    int64_t last_pts = -1;
    int64_t deadline = now_ms() + opt->timeout_ms;

    while (!output_eos) {
        if (now_ms() > deadline) {
            fprintf(stderr, "超过 %" PRId64 " ms 仍未收到 EOS，已解 %" PRId64 " 帧\n", opt->timeout_ms,
                    decoded);
            return EXIT_FAILURE;
        }
        if (!input_eos && next < units) {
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
                check(AMediaCodec_queueInputBuffer(codec, (size_t)index, 0, unit[next].size,
                                                   (uint64_t)next * FRAME_INTERVAL_US,
                                                   AMEDIACODEC_BUFFER_FLAG_KEY_FRAME),
                      "送入一帧");
                ++next;
            }
            // 取不到输入缓冲时不能跳过输出侧：HAL 每一帧都要一个捕获缓冲，那些缓冲
            // 全部交出去之后要等客户端归还，而归还靠本循环的输出分支。输入队列满时
            // 直接 continue 会让两边互相等待，60 帧只出二十几帧、之后永久停在 poll。
        } else if (!input_eos) {
            // 码流喂完：送一个空的带 EOS 标记的输入缓冲，让组件收尾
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
            return EXIT_FAILURE;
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
            if (pixels != NULL) {
                if (first_pts < 0) {
                    first_pts = info.presentationTimeUs;
                    printf("首帧\tpts=%" PRId64 " us\t%zu 字节\n", info.presentationTimeUs, length);
                }
                last_pts = info.presentationTimeUs;
                if (dump != NULL) {
                    size_t offset = (size_t)info.offset;
                    dump_y(&geometry, pixels + offset,
                           length > offset ? length - offset : 0, dump);
                }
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
    check(AMediaCodec_stop(codec), "停止组件");
    AMediaCodec_delete(codec);
    free(unit);
    free(data);

    printf("结果\t帧数=%" PRId64 "\t首帧 pts=%" PRId64 "\t末帧 pts=%" PRId64 "\n", decoded, first_pts,
           last_pts);
    if (decoded == 0) {
        fprintf(stderr, "没有收到任何解码帧\n");
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

static const char *arg_value(int argc, char **argv, int *i) {
    if (*i + 1 >= argc) {
        fprintf(stderr, "%s 缺少参数\n", argv[*i]);
        exit(EXIT_FAILURE);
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
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return EXIT_SUCCESS;
        } else {
            fprintf(stderr, "未知参数: %s\n", argv[i]);
            usage();
            return EXIT_FAILURE;
        }
    }

    if (opt.preferred != NULL) {
        return probe_preferred(opt.preferred);
    }
    if (opt.input == NULL || opt.codec == NULL || opt.width <= 0 || opt.height <= 0) {
        usage();
        return EXIT_FAILURE;
    }
    return decode(&opt);
}
