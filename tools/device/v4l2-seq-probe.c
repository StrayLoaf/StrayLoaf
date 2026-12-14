// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * v4l2-seq-probe：按 Codec2 组件的调用序列在 Venus 节点上重放一遍 ioctl，
 * 每步打印返回码与 errno。
 *
 * 用途：框架侧创建组件失败时，组件只打印一行 ALOGE（例如
 * `V4L2Decoder: ioctl() failed: VIDIOC_G_FMT`），既没有 errno 也没有当时的
 * 队列状态；设备上无法安装 strace，重编 HAL 又要一轮烘焙。本工具在同一节点上
 * 按 V4L2Decoder::setupInputFormat() 与 setupInitialOutput() 的顺序执行一遍，
 * 把每一步的 ioctl、字段与失败原因打印出来，用来分清是驱动对这条序列的真实
 * 反应，还是组件侧参数出错。
 *
 * 序列与 shared/hals/video/v4l2/V4L2Decoder.cpp 一一对应，顺序不能换：
 *   1. QUERYCAP                      hasCapabilities()
 *   2. SUBSCRIBE_EVENT(SOURCE_CHANGE)  start() 里订阅分辨率变化
 *   3. ENUM_FMT(OUTPUT_MPLANE)       确认码流格式受支持
 *   4. G_FMT(OUTPUT_MPLANE)          setFormat 无尺寸时先读当前格式
 *   5. S_FMT(OUTPUT_MPLANE)          按读到的尺寸设码流格式
 *   6. G_FMT(OUTPUT_MPLANE)          allocateBuffers 取 num_planes
 *   7. REQBUFS(OUTPUT_MPLANE) + QUERYBUF
 *   8. STREAMON(OUTPUT_MPLANE)       驱动在这一步初始化会话
 *   9. ENUM_FMT(CAPTURE_MPLANE)      列出候选输出格式
 *  10. ENUM_FRAMESIZES(CAPTURE_MPLANE) 获取最小分辨率
 *  11. S_FMT(CAPTURE_MPLANE)         按最小分辨率配置
 *  12. G_FMT(CAPTURE_MPLANE)         startOutputQueue() 的第一条，组件在这里失败
 *  13. G_CTRL(MIN_BUFFERS_FOR_CAPTURE)
 *  14. S_FMT(CAPTURE_MPLANE)         按码流分辨率配置
 *  15. REQBUFS(CAPTURE_MPLANE)
 *  16. STREAMON(CAPTURE_MPLANE)
 *
 * 第 8 步的 STREAMON(OUTPUT) 排在第 12 步的 G_FMT(CAPTURE) 之前，这是复现的关键：
 * venus-drain 的顺序是先 STREAMON(OUTPUT)、送帧、等 SOURCE_CHANGE 之后才访问
 * CAPTURE，组件却在没有 SOURCE_CHANGE 的状态下直接读取 CAPTURE 格式。
 * --skip-streamon 用来做对照，跳过第 8 步看后面的行为是否随之改变。
 *
 * 构建：
 *   aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static \
 *     tools/device/v4l2-seq-probe.c -o v4l2-seq-probe
 *
 * 用法：
 *   adb push v4l2-seq-probe /data/local/tmp/
 *   adb shell /data/local/tmp/v4l2-seq-probe
 *   adb shell /data/local/tmp/v4l2-seq-probe --codec hevc --width 1920 --height 1080
 *   adb shell /data/local/tmp/v4l2-seq-probe --skip-streamon --stop-on-error
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/videodev2.h>

/* 组件里的 kNumInputBuffers；日志里表现为 (OUTPUT_MPLANE)Requesting 16 buffers */
#define DEFAULT_INPUT_BUFFERS 16
/* 组件里的 kDefaultNumOutputBuffers：venus 不实现 MIN_BUFFERS_FOR_CAPTURE */
#define DEFAULT_OUTPUT_BUFFERS 32
/* 一帧码流的请求尺寸。组件传的是 C2 给的 inputBufferSize，取值不影响格式协商。 */
#define INPUT_BUFFER_SIZE (1u << 20)

struct options {
	const char *device;
	const char *codec;
	uint32_t width;
	uint32_t height;
	unsigned input_buffers;
	unsigned output_buffers;
	enum v4l2_memory memory;
	bool stop_on_error;
	bool skip_streamon;
};

/* 失败计数：任何一步返回错误都累加，最终据此确定退出码 */
static unsigned failures;

static void usage(void)
{
	fprintf(stderr,
		"用法: v4l2-seq-probe [选项]\n"
		"  --device <路径>     V4L2 节点，缺省 /dev/video1\n"
		"  --codec <名>        h264、hevc、vp8、vp9，缺省 h264\n"
		"  --width <n>         码流宽度，缺省 1280\n"
		"  --height <n>        码流高度，缺省 720\n"
		"  --input-buffers <n> 输入队列长度，缺省 16\n"
		"  --output-buffers <n> 输出队列长度，缺省 32\n"
		"  --memory <类型>     dmabuf 或 mmap，缺省 dmabuf（与组件一致）\n"
		"  --skip-streamon     跳过 STREAMON(OUTPUT)，用于对照\n"
		"  --stop-on-error     遇到失败立即停止\n");
}

static int xioctl(int fd, unsigned long request, void *arg)
{
	int ret;

	do {
		ret = ioctl(fd, request, arg);
	} while (ret == -1 && errno == EINTR);
	return ret;
}

static const char *fourcc_str(uint32_t fourcc, char *buf)
{
	buf[0] = (char)(fourcc & 0x7f);
	buf[1] = (char)((fourcc >> 8) & 0x7f);
	buf[2] = (char)((fourcc >> 16) & 0x7f);
	buf[3] = (char)((fourcc >> 24) & 0x7f);
	buf[4] = '\0';
	return buf;
}

/* 成功与失败各一行，失败带上 errno 与 strerror；返回是否继续 */
static bool step_fail(const struct options *opt, const char *what, int err)
{
	failures++;
	printf("失败\t%s\terrno=%d (%s)\n", what, err, strerror(err));
	return !opt->stop_on_error;
}

static bool step_ok(const char *what)
{
	printf("成功\t%s\n", what);
	return true;
}

static void dump_format(const char *tag, const struct v4l2_format *fmt)
{
	const char *type = "?";

	if (fmt->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
		type = "OUTPUT_MPLANE";
	else if (fmt->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
		type = "CAPTURE_MPLANE";

	char name[5];

	printf("    %s\t%s\t%ux%u\tfourcc=%s\tplanes=%u\tsizeimage=%u\tbytesperline=%u\n",
	       tag, type, fmt->fmt.pix_mp.width, fmt->fmt.pix_mp.height,
	       fourcc_str(fmt->fmt.pix_mp.pixelformat, name), fmt->fmt.pix_mp.num_planes,
	       fmt->fmt.pix_mp.plane_fmt[0].sizeimage,
	       fmt->fmt.pix_mp.plane_fmt[0].bytesperline);
}

static uint32_t codec_pixfmt(const char *codec)
{
	if (strcmp(codec, "h264") == 0)
		return V4L2_PIX_FMT_H264;
	if (strcmp(codec, "hevc") == 0)
		return V4L2_PIX_FMT_HEVC;
	if (strcmp(codec, "vp8") == 0)
		return V4L2_PIX_FMT_VP8;
	if (strcmp(codec, "vp9") == 0)
		return V4L2_PIX_FMT_VP9;
	fprintf(stderr, "错误: 未知 codec %s\n", codec);
	exit(2);
}

/* 组件只接受这几种输出格式；枚举结果按此过滤，与 kSupportedOutputFourccs 一致 */
static bool output_fourcc_supported(uint32_t fourcc)
{
	switch (fourcc) {
	case V4L2_PIX_FMT_YUV420:
	case V4L2_PIX_FMT_YVU420:
	case V4L2_PIX_FMT_NV12:
	case V4L2_PIX_FMT_NV21:
		return true;
	default:
		return false;
	}
}

/* 用 ENUM_FMT 枚举一条队列的全部候选格式，返回第一条被组件接受的 */
static uint32_t enumerate_formats(const struct options *opt, int fd, enum v4l2_buf_type type)
{
	uint32_t picked = 0;
	unsigned index;
	char name[5];

	printf("---\tENUM_FMT(%s)\n",
	       type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE ? "OUTPUT_MPLANE" : "CAPTURE_MPLANE");
	for (index = 0;; index++) {
		struct v4l2_fmtdesc desc;
		memset(&desc, 0, sizeof(desc));
		desc.index = index;
		desc.type = type;
		if (xioctl(fd, VIDIOC_ENUM_FMT, &desc) < 0) {
			/* 枚举结束以 EINVAL 表示，其余错误单独报 */
			if (errno != EINVAL)
				step_fail(opt, "VIDIOC_ENUM_FMT", errno);
			break;
		}
		printf("    [%u]\t%s\t%s\n", index, fourcc_str(desc.pixelformat, name),
		       desc.description);
		if (type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE && picked == 0 &&
		    output_fourcc_supported(desc.pixelformat))
			picked = desc.pixelformat;
	}
	return picked;
}

/* 组件的 getSupportedResolution：以 ENUM_FRAMESIZES 的第一档作为最小分辨率 */
static void min_resolution(const struct options *opt, int fd, uint32_t pixfmt,
			   uint32_t *min_w, uint32_t *min_h)
{
	struct v4l2_frmsizeenum size;
	char name[5];

	*min_w = 0;
	*min_h = 0;
	memset(&size, 0, sizeof(size));
	size.index = 0;
	size.pixel_format = pixfmt;
	if (xioctl(fd, VIDIOC_ENUM_FRAMESIZES, &size) < 0) {
		step_fail(opt, "VIDIOC_ENUM_FRAMESIZES", errno);
		return;
	}
	if (size.type == V4L2_FRMSIZE_TYPE_STEPWISE) {
		*min_w = size.stepwise.min_width;
		*min_h = size.stepwise.min_height;
	} else {
		*min_w = size.discrete.width;
		*min_h = size.discrete.height;
	}
	printf("    min\t%s\t%ux%u\n", fourcc_str(pixfmt, name), *min_w, *min_h);
}

static void get_format(const struct options *opt, int fd, enum v4l2_buf_type type,
		       struct v4l2_format *fmt, const char *tag)
{
	memset(fmt, 0, sizeof(*fmt));
	fmt->type = type;
	if (xioctl(fd, VIDIOC_G_FMT, fmt) < 0) {
		step_fail(opt, tag, errno);
		return;
	}
	step_ok(tag);
	dump_format(tag, fmt);
}

static bool set_format(const struct options *opt, int fd, struct v4l2_format *fmt, const char *tag)
{
	if (xioctl(fd, VIDIOC_S_FMT, fmt) < 0) {
		return step_fail(opt, tag, errno);
	}
	step_ok(tag);
	dump_format(tag, fmt);
	return true;
}

/* 组件的 allocateBuffers：先 G_FMT 读取 num_planes，再 REQBUFS，再逐片 QUERYBUF */
static bool allocate_buffers(const struct options *opt, int fd, enum v4l2_buf_type type,
			     unsigned count, const char *tag)
{
	struct v4l2_format fmt;
	struct v4l2_requestbuffers req;
	unsigned i;

	memset(&fmt, 0, sizeof(fmt));
	fmt.type = type;
	if (xioctl(fd, VIDIOC_G_FMT, &fmt) < 0)
		return step_fail(opt, "VIDIOC_G_FMT(取 planes)", errno);

	memset(&req, 0, sizeof(req));
	req.count = count;
	req.type = type;
	req.memory = opt->memory;
	if (xioctl(fd, VIDIOC_REQBUFS, &req) < 0)
		return step_fail(opt, tag, errno);
	if (req.count < count) {
		printf("    注意\t%s\t请求 %u 片，实际 %u 片\n", tag, count, req.count);
	}
	step_ok(tag);

	for (i = 0; i < req.count; i++) {
		struct v4l2_buffer buf;
		struct v4l2_plane planes[VIDEO_MAX_PLANES];

		memset(&buf, 0, sizeof(buf));
		memset(planes, 0, sizeof(planes));
		buf.type = type;
		buf.memory = opt->memory;
		buf.index = i;
		buf.length = fmt.fmt.pix_mp.num_planes;
		buf.m.planes = planes;
		if (xioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) {
			printf("失败\tVIDIOC_QUERYBUF[%u]\terrno=%d (%s)\n", i, errno,
			       strerror(errno));
			failures++;
			return !opt->stop_on_error;
		}
	}
	step_ok("VIDIOC_QUERYBUF(全部)");
	return true;
}

static void run(const struct options *opt)
{
	const uint32_t codec_fmt = codec_pixfmt(opt->codec);
	enum v4l2_buf_type out_type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	enum v4l2_buf_type cap_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	char name[5];
	struct v4l2_capability cap;
	struct v4l2_format fmt;
	uint32_t cap_fmt;
	uint32_t min_w, min_h;
	int fd;

	printf("设备\t%s\tcodec=%s (%s)\t%ux%u\tmemory=%s\n", opt->device, opt->codec,
	       fourcc_str(codec_fmt, name), opt->width, opt->height,
	       opt->memory == V4L2_MEMORY_DMABUF ? "dmabuf" : "mmap");

	fd = open(opt->device, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		printf("失败\topen\terrno=%d (%s)\n", errno, strerror(errno));
		exit(2);
	}

	/* 1. QUERYCAP */
	memset(&cap, 0, sizeof(cap));
	if (xioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
		step_fail(opt, "VIDIOC_QUERYCAP", errno);
		goto out;
	}
	step_ok("VIDIOC_QUERYCAP");
	printf("    card\t%s\tcaps=0x%08x\tdevice_caps=0x%08x\n", cap.card, cap.capabilities,
	       cap.device_caps);

	/* 2. SUBSCRIBE_EVENT */
	{
		struct v4l2_event_subscription sub;

		memset(&sub, 0, sizeof(sub));
		sub.type = V4L2_EVENT_SOURCE_CHANGE;
		if (xioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &sub) < 0) {
			if (!step_fail(opt, "VIDIOC_SUBSCRIBE_EVENT(SOURCE_CHANGE)", errno))
				goto out;
		} else {
			step_ok("VIDIOC_SUBSCRIBE_EVENT(SOURCE_CHANGE)");
		}
	}

	/* 3. 枚举 OUTPUT 格式，确认码流格式在列表里 */
	enumerate_formats(opt, fd, out_type);

	/* 4、5. 无尺寸时先 G_FMT 再按读到的尺寸 S_FMT（组件的 setFormat 分支） */
	get_format(opt, fd, out_type, &fmt, "VIDIOC_G_FMT(OUTPUT_MPLANE, 取当前)");
	memset(&fmt, 0, sizeof(fmt));
	fmt.type = out_type;
	fmt.fmt.pix_mp.pixelformat = codec_fmt;
	fmt.fmt.pix_mp.num_planes = 1;
	fmt.fmt.pix_mp.plane_fmt[0].sizeimage = INPUT_BUFFER_SIZE;
	if (!set_format(opt, fd, &fmt, "VIDIOC_S_FMT(OUTPUT_MPLANE)"))
		goto out;

	/* 6、7. 输入队列 */
	if (!allocate_buffers(opt, fd, out_type, opt->input_buffers,
			      "VIDIOC_REQBUFS(OUTPUT_MPLANE)"))
		goto out;

	/* 8. STREAMON(OUTPUT)：驱动在这里初始化固件会话 */
	if (opt->skip_streamon) {
		printf("---\t跳过 VIDIOC_STREAMON(OUTPUT_MPLANE)\n");
	} else {
		if (xioctl(fd, VIDIOC_STREAMON, &out_type) < 0) {
			if (!step_fail(opt, "VIDIOC_STREAMON(OUTPUT_MPLANE)", errno))
				goto out;
		} else {
			step_ok("VIDIOC_STREAMON(OUTPUT_MPLANE)");
		}
	}

	/* 9、10、11. 组件的 setupMinimalOutputFormat：选择第一条受支持的输出格式，
	 * 按最小分辨率配置 */
	cap_fmt = enumerate_formats(opt, fd, cap_type);
	if (cap_fmt == 0) {
		printf("失败\t输出格式\t没有任何组件支持的格式\n");
		failures++;
		goto out;
	}
	min_resolution(opt, fd, cap_fmt, &min_w, &min_h);
	if (min_w == 0 || min_h == 0) {
		min_w = 128;
		min_h = 128;
	}
	memset(&fmt, 0, sizeof(fmt));
	fmt.type = cap_type;
	fmt.fmt.pix_mp.pixelformat = cap_fmt;
	fmt.fmt.pix_mp.width = min_w;
	fmt.fmt.pix_mp.height = min_h;
	fmt.fmt.pix_mp.num_planes = 1;
	if (!set_format(opt, fd, &fmt, "VIDIOC_S_FMT(CAPTURE_MPLANE, 最小分辨率)"))
		goto out;

	/* 12. 组件在这里失败：没有 SOURCE_CHANGE 的状态下读取 CAPTURE 格式 */
	get_format(opt, fd, cap_type, &fmt, "VIDIOC_G_FMT(CAPTURE_MPLANE)");

	/* 13. G_CTRL */
	{
		struct v4l2_control ctrl;

		memset(&ctrl, 0, sizeof(ctrl));
		ctrl.id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE;
		if (xioctl(fd, VIDIOC_G_CTRL, &ctrl) < 0)
			step_fail(opt, "VIDIOC_G_CTRL(MIN_BUFFERS_FOR_CAPTURE)", errno);
		else
			printf("成功\tVIDIOC_G_CTRL(MIN_BUFFERS_FOR_CAPTURE)\tvalue=%d\n",
			       ctrl.value);
	}

	/* 14、15. 按码流分辨率重配 CAPTURE 并申请缓冲 */
	memset(&fmt, 0, sizeof(fmt));
	fmt.type = cap_type;
	fmt.fmt.pix_mp.pixelformat = cap_fmt;
	fmt.fmt.pix_mp.width = opt->width;
	fmt.fmt.pix_mp.height = opt->height;
	fmt.fmt.pix_mp.num_planes = 1;
	if (!set_format(opt, fd, &fmt, "VIDIOC_S_FMT(CAPTURE_MPLANE, 码流分辨率)"))
		goto out;
	if (!allocate_buffers(opt, fd, cap_type, opt->output_buffers,
			      "VIDIOC_REQBUFS(CAPTURE_MPLANE)"))
		goto out;

	/* 16. STREAMON(CAPTURE) */
	if (xioctl(fd, VIDIOC_STREAMON, &cap_type) < 0)
		step_fail(opt, "VIDIOC_STREAMON(CAPTURE_MPLANE)", errno);
	else
		step_ok("VIDIOC_STREAMON(CAPTURE_MPLANE)");

out:
	close(fd);
}

static const char *arg_value(int argc, char **argv, int *i, const char *flag)
{
	if (*i + 1 >= argc) {
		fprintf(stderr, "错误: %s 需要一个值\n", flag);
		exit(2);
	}
	return argv[++*i];
}

int main(int argc, char **argv)
{
	struct options opt = {
		.device = "/dev/video1",
		.codec = "h264",
		.width = 1280,
		.height = 720,
		.input_buffers = DEFAULT_INPUT_BUFFERS,
		.output_buffers = DEFAULT_OUTPUT_BUFFERS,
		.memory = V4L2_MEMORY_DMABUF,
	};
	int i;

	for (i = 1; i < argc; i++) {
		const char *arg = argv[i];

		if (strcmp(arg, "--device") == 0)
			opt.device = arg_value(argc, argv, &i, arg);
		else if (strcmp(arg, "--codec") == 0)
			opt.codec = arg_value(argc, argv, &i, arg);
		else if (strcmp(arg, "--width") == 0)
			opt.width = (uint32_t)strtoul(arg_value(argc, argv, &i, arg), NULL, 0);
		else if (strcmp(arg, "--height") == 0)
			opt.height = (uint32_t)strtoul(arg_value(argc, argv, &i, arg), NULL, 0);
		else if (strcmp(arg, "--input-buffers") == 0)
			opt.input_buffers =
				(unsigned)strtoul(arg_value(argc, argv, &i, arg), NULL, 0);
		else if (strcmp(arg, "--output-buffers") == 0)
			opt.output_buffers =
				(unsigned)strtoul(arg_value(argc, argv, &i, arg), NULL, 0);
		else if (strcmp(arg, "--memory") == 0) {
			const char *value = arg_value(argc, argv, &i, arg);

			if (strcmp(value, "dmabuf") == 0)
				opt.memory = V4L2_MEMORY_DMABUF;
			else if (strcmp(value, "mmap") == 0)
				opt.memory = V4L2_MEMORY_MMAP;
			else {
				fprintf(stderr, "错误: --memory 只接受 dmabuf 或 mmap\n");
				return 2;
			}
		} else if (strcmp(arg, "--skip-streamon") == 0)
			opt.skip_streamon = true;
		else if (strcmp(arg, "--stop-on-error") == 0)
			opt.stop_on_error = true;
		else if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
			usage();
			return 0;
		} else {
			fprintf(stderr, "错误: 未知参数 %s\n", arg);
			usage();
			return 2;
		}
	}

	run(&opt);

	printf("---\t失败 %u 步\n", failures);
	return failures == 0 ? 0 : 1;
}
