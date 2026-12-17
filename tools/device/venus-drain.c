// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * venus-drain：在 Venus 解码器上执行完整的一轮「送完码流、发送 STOP、等待 LAST」，
 * 把结果打印成一行统计。
 *
 * 判据来自改进清单第 1 项：固件在 drain 期间可能回一条不带有效 tag 的空 EOS 通知，
 * 驱动的 vdec_buf_done() 找不到对应 CAPTURE 缓冲区时直接返回，LAST 随之丢失，用户
 * 态只能等待超时。程序因此同时记录四件事：
 *   - CAPTURE 缓冲区带回 V4L2_BUF_FLAG_LAST 的个数；
 *   - V4L2_EVENT_EOS 的个数；
 *   - 空 CAPTURE 被判定成 VB2_BUF_STATE_ERROR 的个数（bytesused 为 0 且没有 LAST）；
 *   - SOURCE_CHANGE 的次数，用来核对格式协商是否按预期发生。
 *
 * 会话流程按 venus 的状态机执行，顺序不能换：
 *   1. S_FMT(OUTPUT) 设码流格式，REQBUFS 后 STREAMON(OUTPUT)，
 *      驱动在 vdec_start_output() 里完成会话初始化（hfi_session_start）；
 *   2. 送第一帧，固件解析码流头后发 SOURCE_CHANGE，驱动把状态从 INIT 移到
 *      CAPTURE_SETUP；
 *   3. 收到 SOURCE_CHANGE 才配置 CAPTURE：G_FMT 读取真实分辨率、S_FMT、REQBUFS
 *      （这里把状态转到 STOPPED）、QBUF 全部缓冲区、STREAMON(CAPTURE)，
 *      驱动在 vdec_start_capture() 的 STOPPED 分支里分配 DPB 并进入 DECODING；
 *   4. 继续送帧，STOP 后等待 LAST。
 * 在 STREAMON(OUTPUT) 之前 QBUF CAPTURE 或提前 STREAMON(CAPTURE)，缓冲区都不会交给
 * 固件（vdec_start_capture() 在 OUTPUT 未 streamon 时直接返回），固件一帧也回不来。
 *
 * 码流按帧切好再送入：Annex-B（H.264、HEVC）按访问单元切分，VP9 读取 IVF 的帧表。
 * 固件按完整帧解析，逐帧送入才能让 drain 落在帧边界上。切分以起始码为边界，让每个
 * 访问单元都保留起始码；以 NAL 头为边界时，每个访问单元的首个 NAL 都会丢掉起始码，
 * 固件扫描时直接跳过它。
 *
 * 同时在固件手里的输入缓冲区默认限 8 片（--inflight 可改）。一次把队列填满会让
 * 固件把所有帧当参考保留，hw_pic 与 colloc 池子耗尽后不再归还输入。
 *
 * 构建：
 *   aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static tools/device/venus-drain.c \
 *     -o venus-drain
 *
 * 用法：
 *   venus-drain --codec h264 --input h264.264 --width 1280 --height 720 --loops 3
 *   venus-drain --device /dev/video1 --codec vp9 --input vp9.ivf
 *   venus-drain --codec h264 --input h264.264 --inflight 4 --dump out.nv12
 *   venus-drain --codec h264 --input h264-nob.264 --ts --inflight 1 --stop-delay 500
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <linux/videodev2.h>

/* 队列上限：venus 会按固件要求调整 CAPTURE 数量，实际个数以 REQBUFS 回收值为准 */
#define MAX_BUFS 32
/* 两个队列都设为 32：固件在 output 队列不足 32 时会零星丢帧或直接把输入标记成
 * DATACORRUPT（见 LoA 线主线内核的缓冲数量记录），这是本板固件验证过的取值。 */
#define OUT_BUFS 32
#define CAP_BUFS 32
/* drain 之后等待 LAST 的上限。驱动侧的 flush 有秒级 TIMEOUT，这里预留足够余量。 */
#define DRAIN_TIMEOUT_MS 5000
/* 单轮送帧期间等待缓冲区的上限，防止固件卡住时程序无法返回。 */
#define FEED_TIMEOUT_MS 5000
/* 同时在固件手里的输入缓冲区上限。一次把 32 片全部送入会让固件把 32 帧全部
 * 当参考保留，hw_pic（池子只有 10 个）与 colloc 耗尽后不再归还输入，实测卡在
 * 「No colmv buffer available」。ffmpeg 的 v4l2_m2m 只保持少数几片在途，这里
 * 默认设为 8；REQBUFS 仍是 32，不影响队列长度。
 */
#define DEFAULT_INFLIGHT 8
/* 等待固件解析出码流头的上限。首帧解析通常几十毫秒，5 秒足够。 */
#define CONFIG_TIMEOUT_MS 5000

struct plane {
	void *addr;
	size_t len;
};

struct queue {
	struct plane planes[MAX_BUFS][VIDEO_MAX_PLANES];
	unsigned int nplanes[MAX_BUFS];
	unsigned int count;
	bool streamed;
};

struct frame {
	const uint8_t *data;
	size_t len;
};

struct clip {
	uint8_t *data;
	size_t size;
	struct frame *frames;
	unsigned int count;
};

struct stats {
	unsigned int fed;
	unsigned int done;
	unsigned int errors;
	unsigned int last;
	unsigned int eos_event;
	unsigned int resets;
	unsigned int dumped;
	bool timed_out;
};

static enum v4l2_buf_type out_type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
static enum v4l2_buf_type cap_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

/* --linger：drain 收尾后先停住，用来分辨固件断言发生在 EOS 处理还是会话 teardown */
static unsigned int linger_ms;

/* --kmsg：把关键步骤写成 kmsg 标记，与固件日志落在同一条时间线上 */
static int kmsg_fd = -1;

/* ------------------------------------------------------------------ 通用 */

static void mark(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	int len;

	if (kmsg_fd < 0)
		return;
	len = snprintf(buf, sizeof(buf), "<6>[venus-drain] ");
	va_start(ap, fmt);
	len += vsnprintf(buf + len, sizeof(buf) - (size_t)len, fmt, ap);
	va_end(ap);
	if (len > (int)sizeof(buf) - 2)
		len = (int)sizeof(buf) - 2;
	buf[len++] = '\n';
	if (write(kmsg_fd, buf, (size_t)len) < 0)
		kmsg_fd = -1;
}

static int xioctl(int fd, unsigned long request, void *arg)
{
	int ret;

	do {
		ret = ioctl(fd, request, arg);
	} while (ret == -1 && errno == EINTR);
	return ret;
}

static void die(const char *what)
{
	fprintf(stderr, "错误: %s: %s\n", what, strerror(errno));
	exit(2);
}

/* ------------------------------------------------------------------ 码流 */

static void clip_load(struct clip *clip, const char *path)
{
	struct stat st;
	int fd;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		die(path);
	if (fstat(fd, &st) < 0)
		die("fstat");

	clip->size = (size_t)st.st_size;
	clip->data = mmap(NULL, clip->size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (clip->data == MAP_FAILED)
		die("mmap 码流");
	close(fd);

	/* 帧表上限：最短的帧也有几十字节，按 size/4 够用 */
	clip->frames = calloc(clip->size / 4 + 16, sizeof(*clip->frames));
	if (!clip->frames)
		die("calloc 帧表");
}

static void clip_push(struct clip *clip, size_t start, size_t len)
{
	if (len == 0)
		return;
	clip->frames[clip->count].data = clip->data + start;
	clip->frames[clip->count].len = len;
	clip->count++;
}

static size_t start_code(const uint8_t *p, size_t avail)
{
	if (avail >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1)
		return 4;
	if (avail >= 3 && p[0] == 0 && p[1] == 0 && p[2] == 1)
		return 3;
	return 0;
}

static bool nal_is_vcl(const uint8_t *nal, size_t len, int hevc)
{
	unsigned int type;

	if (len == 0)
		return false;
	/* nal 指向起始码之后，首个字节是 NAL 头 */
	if (hevc)
		type = (nal[0] >> 1) & 0x3f;
	else
		type = nal[0] & 0x1f;

	if (hevc)
		return type <= 31;
	return type >= 1 && type <= 5;
}

/*
 * 本 NAL 是否开始一张新图像。多 slice 帧的后续 slice 不能切开，否则固件会把每个
 * slice 当作一帧，输入时间戳重复并产生大量错误帧。
 *
 * H.264 的 slice header 以 ue(v) first_mb_in_slice 开头，值为 0 的编码是单比特 1，
 * 也就是 NAL 头后首字节最高位；HEVC 的 slice header 首比特是
 * first_slice_segment_in_pic_flag。两者都能在不解码 RBSP 的情况下读到。
 */
static bool nal_starts_picture(const uint8_t *nal, size_t len, int hevc)
{
	if (hevc)
		return len > 2 && (nal[2] & 0x80);
	return len > 1 && (nal[1] & 0x80);
}

/*
 * Annex-B 切访问单元：已有 VCL 的访问单元遇到非 VCL NAL（参数集、SEI、AUD 等）
 * 或新图像的首个 slice 时切开，同一张图像的后续 slice 留在同一帧。每帧都保留
 * 起始码，固件按帧解析的输入因此完整。
 */
static void annexb_frames(struct clip *clip, int hevc)
{
	size_t pos = 0;
	/* nal_code 是本 NAL 起始码的位置，nal_start 是起始码之后 NAL 头的位置 */
	size_t nal_code = 0;
	size_t nal_start = 0;
	size_t cur_start = 0;
	bool have_cur = false;
	bool cur_has_vcl = false;
	bool started = false;

	while (pos + 3 <= clip->size) {
		size_t sc = start_code(clip->data + pos, clip->size - pos);

		if (!sc) {
			pos++;
			continue;
		}
		/* 找到下一个起始码即确定本 NAL 的边界。帧边界取起始码的位置：
		 * 丢掉起始码之后，固件扫描 NAL 时会跳过整段数据（首个 NAL 的 SPS
		 * 就是因此从来没被解析过）。
		 */
		if (started) {
			size_t len = pos - nal_start;
			const uint8_t *nal = clip->data + nal_start;
			bool vcl = nal_is_vcl(nal, len, hevc);
			bool boundary = cur_has_vcl &&
				(!vcl || nal_starts_picture(nal, len, hevc));

			if (!have_cur) {
				cur_start = nal_code;
				have_cur = true;
			} else if (boundary) {
				clip_push(clip, cur_start, nal_code - cur_start);
				cur_start = nal_code;
				cur_has_vcl = false;
			}
			if (vcl)
				cur_has_vcl = true;
		}
		nal_code = pos;
		nal_start = pos + sc;
		pos = nal_start;
		started = true;
	}

	if (started) {
		size_t len = clip->size - nal_start;
		const uint8_t *nal = clip->data + nal_start;
		bool vcl = nal_is_vcl(nal, len, hevc);

		if (!have_cur) {
			cur_start = nal_code;
			have_cur = true;
		} else if (cur_has_vcl && vcl && nal_starts_picture(nal, len, hevc)) {
			clip_push(clip, cur_start, nal_code - cur_start);
			cur_start = nal_code;
			cur_has_vcl = false;
		}
		if (vcl)
			cur_has_vcl = true;
	}
	if (!have_cur)
		return;

	/* 末尾只有非 VCL NAL 时并回上一帧，不产生只有参数集的空帧 */
	if (!cur_has_vcl && clip->count > 0) {
		clip->frames[clip->count - 1].len =
			clip->size - (size_t)(clip->frames[clip->count - 1].data - clip->data);
		return;
	}
	clip_push(clip, cur_start, clip->size - cur_start);
}

/*
 * 把首个访问单元开头的参数集单独切成一个输入缓冲，供核对固件对参数集缓冲的处理。
 * 拆分只动前半段：余下部分仍以起始码开头。返回是否发生了拆分；首 NAL 不是参数集
 * 时不拆。
 */
static bool split_params(struct clip *clip, int hevc)
{
	const uint8_t *p;
	size_t len, off = 0, params_len = 0;
	bool saw_param = false;

	if (clip->count == 0)
		return false;

	p = clip->frames[0].data;
	len = clip->frames[0].len;

	while (off + 3 <= len) {
		size_t sc = start_code(p + off, len - off);
		size_t nal, end;
		unsigned int type;
		bool is_param;

		if (!sc)
			break;

		nal = off + sc;
		if (nal >= len)
			break;
		/* 下一个起始码的位置就是本 NAL 的结束；末尾的 NAL 到缓冲结束为止 */
		end = len;
		for (size_t i = nal; i + 3 <= len; i++) {
			if (start_code(p + i, len - i)) {
				end = i;
				break;
			}
		}

		if (hevc) {
			type = (p[nal] >> 1) & 0x3f;
			is_param = type >= 32 && type <= 34;
		} else {
			type = p[nal] & 0x1f;
			is_param = type == 7 || type == 8;
		}

		if (!is_param)
			break;

		saw_param = true;
		params_len = end;
		off = end;
	}

	/* 全缓冲都是参数集时拆完就没有图像数据，不拆 */
	if (!saw_param || params_len == 0 || params_len >= len)
		return false;

	memmove(&clip->frames[1], &clip->frames[0], clip->count * sizeof(clip->frames[0]));
	clip->frames[0].data = p;
	clip->frames[0].len = params_len;
	clip->frames[1].data = p + params_len;
	clip->frames[1].len = len - params_len;
	clip->count++;

	return true;
}

struct ivf_header {
	char signature[4];
	uint16_t version;
	uint16_t header_len;
	char fourcc[4];
	uint16_t width;
	uint16_t height;
	uint32_t rate;
	uint32_t scale;
	uint32_t frame_count;
	uint32_t unused;
} __attribute__((packed));

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
	       (uint32_t)p[3] << 24;
}

static void ivf_frames(struct clip *clip, unsigned int *width, unsigned int *height)
{
	struct ivf_header header;
	size_t pos;

	if (clip->size < sizeof(header)) {
		fprintf(stderr, "错误: IVF 头不完整\n");
		exit(2);
	}
	memcpy(&header, clip->data, sizeof(header));
	if (memcmp(header.signature, "DKIF", 4) != 0) {
		fprintf(stderr, "错误: 不是 IVF 文件\n");
		exit(2);
	}
	/* 文件里写着分辨率时以它为准，省掉命令行参数 */
	if (header.width && header.height) {
		*width = header.width;
		*height = header.height;
	}
	/* IVF 帧记录：4 字节长度、8 字节时间戳、随后是帧数据 */
	pos = header.header_len;
	while (pos + 12 <= clip->size) {
		uint32_t len = le32(clip->data + pos);

		if (pos + 12 + len > clip->size)
			break;
		clip_push(clip, pos + 12, len);
		pos += 12 + len;
	}
}

/* --------------------------------------------------------------- V4L2 链路 */

static int open_decoder(const char *wanted)
{
	int fd;

	if (wanted) {
		fd = open(wanted, O_RDWR | O_NONBLOCK);
		if (fd < 0)
			die(wanted);
		return fd;
	}

	for (int index = 0; index < 32; index++) {
		struct v4l2_capability cap;
		char path[64];

		snprintf(path, sizeof(path), "/dev/video%d", index);
		fd = open(path, O_RDWR | O_NONBLOCK);
		if (fd < 0)
			continue;
		if (xioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
			close(fd);
			continue;
		}
		if (!(cap.device_caps & V4L2_CAP_VIDEO_M2M_MPLANE)) {
			close(fd);
			continue;
		}
		if (!strstr((const char *)cap.card, "decoder")) {
			close(fd);
			continue;
		}
		printf("设备 %s：%s\n", path, cap.card);
		return fd;
	}
	fprintf(stderr, "错误: 未找到 Venus 解码器节点，用 --device 指定\n");
	exit(2);
}

static uint32_t codec_pixelformat(const char *codec)
{
	if (!strcmp(codec, "h264"))
		return V4L2_PIX_FMT_H264;
	if (!strcmp(codec, "hevc"))
		return V4L2_PIX_FMT_HEVC;
	if (!strcmp(codec, "vp9"))
		return V4L2_PIX_FMT_VP9;
	fprintf(stderr, "错误: 不认识的 codec %s\n", codec);
	exit(2);
}

static void set_format(int fd, enum v4l2_buf_type type, uint32_t pixelformat,
		       unsigned int *width, unsigned int *height)
{
	struct v4l2_format fmt = {
		.type = type,
	};
	struct v4l2_pix_format_mplane *pix = &fmt.fmt.pix_mp;

	pix->width = *width;
	pix->height = *height;
	pix->pixelformat = pixelformat;
	pix->num_planes = 1;
	pix->plane_fmt[0].sizeimage = *width * *height * 2;
	if (type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
		pix->plane_fmt[0].bytesperline = *width;

	if (xioctl(fd, VIDIOC_S_FMT, &fmt) < 0)
		die("VIDIOC_S_FMT");
	*width = pix->width;
	*height = pix->height;
}

static void get_capture_format(int fd, unsigned int *width, unsigned int *height)
{
	struct v4l2_format fmt = {
		.type = cap_type,
	};

	if (xioctl(fd, VIDIOC_G_FMT, &fmt) < 0)
		die("VIDIOC_G_FMT(CAPTURE)");
	*width = fmt.fmt.pix_mp.width;
	*height = fmt.fmt.pix_mp.height;
}

static void queue_reqbufs(int fd, enum v4l2_buf_type type, struct queue *queue,
			  unsigned int want)
{
	struct v4l2_requestbuffers req = {
		.type = type,
		.memory = V4L2_MEMORY_MMAP,
		.count = want,
	};

	if (xioctl(fd, VIDIOC_REQBUFS, &req) < 0)
		die("VIDIOC_REQBUFS");
	if (req.count < 1) {
		fprintf(stderr, "错误: %d 号队列没有分配到缓冲区\n", type);
		exit(2);
	}
	if (req.count > MAX_BUFS) {
		fprintf(stderr, "错误: %d 号队列分配了 %u 个缓冲区，超出上限 %d\n",
			type, req.count, MAX_BUFS);
		exit(2);
	}

	for (unsigned int index = 0; index < req.count; index++) {
		struct v4l2_buffer buf = {
			.type = type,
			.memory = V4L2_MEMORY_MMAP,
			.index = index,
		};
		struct v4l2_plane planes[VIDEO_MAX_PLANES] = { 0 };

		buf.m.planes = planes;
		buf.length = VIDEO_MAX_PLANES;
		if (xioctl(fd, VIDIOC_QUERYBUF, &buf) < 0)
			die("VIDIOC_QUERYBUF");

		queue->nplanes[index] = buf.length;
		for (unsigned int p = 0; p < buf.length; p++) {
			queue->planes[index][p].len = planes[p].length;
			queue->planes[index][p].addr = mmap(NULL, planes[p].length,
							    PROT_READ | PROT_WRITE,
							    MAP_SHARED, fd,
							    planes[p].m.mem_offset);
			if (queue->planes[index][p].addr == MAP_FAILED)
				die("mmap 缓冲区");
		}
	}
	queue->count = req.count;
}

static void queue_release(int fd, enum v4l2_buf_type type, struct queue *queue)
{
	struct v4l2_requestbuffers req = {
		.type = type,
		.memory = V4L2_MEMORY_MMAP,
		.count = 0,
	};

	if (xioctl(fd, VIDIOC_REQBUFS, &req) < 0)
		die("VIDIOC_REQBUFS(释放)");
	queue->count = 0;
}

/* ts_sec 为负时不动时间戳（CAPTURE 缓冲区与不带标记的输入都走这一支）。
 * 输入缓冲区的时间戳由固件原样回填到对应的 FBD，组件正是靠它把输出帧认回
 * work：V4L2Decoder 把 bitstreamId 写进输入缓冲的 tv_sec。
 */
static void queue_buffer(int fd, enum v4l2_buf_type type, unsigned int index,
			 size_t bytesused, long ts_sec)
{
	struct v4l2_buffer buf = {
		.type = type,
		.memory = V4L2_MEMORY_MMAP,
		.index = index,
	};
	struct v4l2_plane planes[VIDEO_MAX_PLANES] = { 0 };

	planes[0].bytesused = bytesused;
	planes[0].length = bytesused;
	buf.m.planes = planes;
	buf.length = 1;
	if (ts_sec >= 0)
		buf.timestamp.tv_sec = ts_sec;
	if (xioctl(fd, VIDIOC_QBUF, &buf) < 0)
		die("VIDIOC_QBUF");
}

/* 非阻塞取一个完成的缓冲区；没有就返回 false。 */
/* 把还原出来的 NV12 帧原样写出，供宿主机与软件解码逐帧比对 */
static FILE *dump_file;

/* vb2 把队列标成错误态（EPIPE）后置位，两个循环都靠它退出 */
static bool queue_broken;

/* 同时在固件手里的输入缓冲区上限，命令行 --inflight 可改 */
static int inflight_limit = DEFAULT_INFLIGHT;

/* --no-stop：不发 V4L2_DEC_CMD_STOP，只测 teardown */
static bool skip_stop;

/* --requeue-last：drain 结束后把带 LAST 的那片 CAPTURE 再还一次队，
 * 用来验证「固件手里还留着一片没还的 YUV」是否就是它 flush 时计数不等的起因。
 */
static bool requeue_last;
static int last_buf_index = -1;

/* --ts：给每个输入缓冲打上访问单元序号（tv_sec）并把每个 FBD 带回的时间戳逐行
 * 打印。固件按输入缓冲回填时间戳，一个缓冲解出两帧就两帧同值，见 venus-notes 的
 * 「H.264 的时间戳重复：工具的访问单元切分」。
 */
static bool stamp_ts;

/* --feed-delay：相邻两次送入之间至少空的毫秒数。慢速喂帧时固件手里只有一片
 * 输入，用来区分「固件取最近提交的输入的时间戳」与按帧记账。
 */
static unsigned int feed_delay_ms;

/* --stop-delay：喂完之后先等一段时间再发 STOP，用来分辨重复时间戳是否只在
 * 「STOP 到达时仍有在飞的帧」时出现。等待期间照常收帧，只收不改变喂入节奏。
 */
static unsigned int stop_delay_ms;

/* --stop-early：送完最后一帧就发 STOP，不等输入缓冲全部还回来。媒体框架一侧
 * 就是这样：CCodec 把访问单元按到达顺序交给组件，组件入队后立即在处理 EOS
 * work 时发 V4L2_DEC_CMD_STOP，固件往往还在解在飞的帧。默认行为（等输入缓冲
 * 全部返回）是 drain 的稳健顺序，用来做对照。
 */
static bool stop_early;

static bool dequeue(int fd, enum v4l2_buf_type type, struct v4l2_buffer *buf,
		    struct v4l2_plane *planes)
{
	memset(buf, 0, sizeof(*buf));
	buf->type = type;
	buf->memory = V4L2_MEMORY_MMAP;
	buf->m.planes = planes;
	buf->length = VIDEO_MAX_PLANES;
	if (xioctl(fd, VIDIOC_DQBUF, buf) < 0) {
		if (errno == EAGAIN)
			return false;
		/* EPIPE：队列已被停止（会话错误或 teardown）。记下后让上层收尾并打统计，
		 * 否则 poll 会一直报错误位，循环原地打转。只在第一次提示，drain 阶段
		 * 每次 DQBUF 都会拿到 EPIPE，重复打印没有信息量。
		 */
		if (errno == EPIPE) {
			if (!queue_broken)
				fprintf(stderr, "队列已被停止（EPIPE，%s）\n",
					type == out_type ? "OUTPUT" : "CAPTURE");
			queue_broken = true;
			return false;
		}
		die("VIDIOC_DQBUF");
	}
	return true;
}

/*
 * 等待就绪事件，返回 revents；返回 0 表示超时。
 *
 * v4l2-mem2mem 的 poll 按队列方向报位：OUTPUT（码流输入）队列有完成缓冲区时报
 * EPOLLOUT|EPOLLWRNORM，CAPTURE 队列才报 EPOLLIN|EPOLLRDNORM，事件队列报 EPOLLPRI。
 * 只等 POLLIN 就永远等不到输入缓冲区被固件还回来。
 */
/* 单调时钟毫秒：drain 的截止时间用它算，不吃系统时间跳变 */
static unsigned long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000ULL + (unsigned long long)ts.tv_nsec / 1000000ULL;
}

static short wait_events(int fd, short events, int timeout_ms)
{
	struct pollfd pfd = {
		.fd = fd,
		.events = events,
	};
	int ret;

	do {
		ret = poll(&pfd, 1, timeout_ms);
	} while (ret == -1 && errno == EINTR);
	if (ret < 0)
		die("poll");
	if (ret == 0)
		return 0;
	return pfd.revents;
}

/* 取走全部待处理事件；返回 SOURCE_CHANGE 的个数，其余事件只计数。 */
static unsigned int drain_events(int fd, struct stats *stats)
{
	unsigned int changes = 0;

	for (;;) {
		struct v4l2_event event;

		memset(&event, 0, sizeof(event));
		if (xioctl(fd, VIDIOC_DQEVENT, &event) < 0)
			break;
		if (event.type == V4L2_EVENT_EOS) {
			stats->eos_event++;
		} else if (event.type == V4L2_EVENT_SOURCE_CHANGE) {
			stats->resets++;
			changes++;
		}
	}
	return changes;
}

/* 收一个 CAPTURE 缓冲区并立刻还回去；返回是否取到。 */
/* 收一个 CAPTURE 缓冲区：统计后按需还回队列；返回是否取到。
 *
 * drain 阶段不再还队：STOP 之后固件已经在收尾，继续把输出缓冲区塞回去会让它
 * 的 Dyn_yuv_queue 溢出，固件在 video_decoder_utils.c:796 断言并报 sys error。
 */
static bool collect_capture(int fd, struct queue *cap, struct v4l2_buffer *buf,
			   struct v4l2_plane *planes, struct stats *stats, bool requeue)
{
	if (!dequeue(fd, cap_type, buf, planes))
		return false;

	stats->done++;
	if (stamp_ts)
		printf("FBD %u\tidx=%u\tts=%ld.%06ld\tbytes=%u\tflags=0x%x\n",
		       stats->done - 1, buf->index, (long)buf->timestamp.tv_sec,
		       (long)buf->timestamp.tv_usec, planes[0].bytesused, buf->flags);
	if (buf->flags & V4L2_BUF_FLAG_LAST) {
		stats->last++;
		last_buf_index = (int)buf->index;
	}
	/* 驱动把「没有 LAST 且 bytesused 为 0」的 CAPTURE 标成 ERROR */
	if ((buf->flags & V4L2_BUF_FLAG_ERROR) && !(buf->flags & V4L2_BUF_FLAG_LAST))
		stats->errors++;

	/* 空缓冲区（EOS、LAST）没有图像数据，不写 dump */
	if (dump_file && planes[0].bytesused && buf->index < cap->count) {
		fwrite(cap->planes[buf->index][0].addr, 1, planes[0].bytesused, dump_file);
		stats->dumped++;
	}

	if (requeue)
		queue_buffer(fd, cap_type, buf->index, planes[0].length, -1);
	return true;
}

/* 定义在 collect_capture 之后，pump_for 需要一个前置声明 */
static void configure_capture(int fd, struct queue *cap);

/*
 * 在 ms 毫秒内持续收帧与事件。--feed-delay 与 --stop-delay 都用它填空档：
 * 等待期间不能让 CAPTURE 队列堆着，否则固件没有缓冲区继续出帧。
 */
static void pump_for(int fd, struct queue *cap, struct stats *stats, bool *cap_ready,
		     unsigned int ms)
{
	unsigned long long until = now_ms() + ms;

	while (now_ms() < until) {
		struct v4l2_buffer buf;
		struct v4l2_plane planes[VIDEO_MAX_PLANES] = { 0 };
		unsigned long long left = until - now_ms();
		short revents;

		if (left > 20)
			left = 20;
		revents = wait_events(fd, POLLIN | POLLPRI, (int)left);
		if (revents & POLLPRI) {
			if (drain_events(fd, stats) && !*cap_ready) {
				configure_capture(fd, cap);
				*cap_ready = true;
			}
		}
		if (*cap_ready && (revents & POLLIN)) {
			while (collect_capture(fd, cap, &buf, planes, stats, true))
				;
		}
		if (queue_broken)
			break;
	}
}

/*
 * SOURCE_CHANGE 之后配置 CAPTURE：REQBUFS 会把驱动状态从 CAPTURE_SETUP 推到
 * STOPPED，随后的 STREAMON(CAPTURE) 才走 vdec_start_capture() 的完整分支。
 */
static void configure_capture(int fd, struct queue *cap)
{
	unsigned int width = 0;
	unsigned int height = 0;
	unsigned int count;
	struct v4l2_selection crop = {
		.type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
		.target = V4L2_SEL_TGT_CROP,
	};
	struct v4l2_selection visible = {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.target = V4L2_SEL_TGT_COMPOSE,
	};

	get_capture_format(fd, &width, &height);
	printf("SOURCE_CHANGE：CAPTURE %ux%u", width, height);
	if (xioctl(fd, VIDIOC_G_SELECTION, &crop) == 0)
		printf("，OUTPUT 裁剪 %ux%u", crop.r.width, crop.r.height);
	if (xioctl(fd, VIDIOC_G_SELECTION, &visible) == 0)
		printf("，可见区域 %ux%u", visible.r.width, visible.r.height);
	printf("\n");

	queue_release(fd, cap_type, cap);
	set_format(fd, cap_type, V4L2_PIX_FMT_NV12, &width, &height);
	queue_reqbufs(fd, cap_type, cap, CAP_BUFS);
	count = cap->count;
	printf("CAPTURE 缓冲区 %u\n", count);

	for (unsigned int i = 0; i < count; i++)
		queue_buffer(fd, cap_type, i, 0, -1);

	if (xioctl(fd, VIDIOC_STREAMON, &cap_type) < 0)
		die("VIDIOC_STREAMON(CAPTURE)");
	cap->streamed = true;
}

static struct stats run_session(int fd, const struct clip *clip, uint32_t pixelformat,
				unsigned int width, unsigned int height)
{
	struct queue out = { 0 };
	struct queue cap = { 0 };
	struct stats stats = { 0 };
	struct v4l2_event_subscription sub = {
		.type = V4L2_EVENT_SOURCE_CHANGE,
		.id = 0,
	};
	struct v4l2_plane planes[VIDEO_MAX_PLANES] = { 0 };
	unsigned int free_stack[MAX_BUFS];
	unsigned int free_n = 0;
	unsigned int next_frame = 0;
	unsigned int inflight = 0;
	bool cap_ready = false;
	unsigned long long drain_deadline;

		if (xioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &sub) < 0)
		die("VIDIOC_SUBSCRIBE_EVENT");

	queue_broken = false;

	set_format(fd, out_type, pixelformat, &width, &height);
	printf("OUTPUT 格式：%ux%u\n", width, height);

	queue_reqbufs(fd, out_type, &out, OUT_BUFS);
	if (xioctl(fd, VIDIOC_STREAMON, &out_type) < 0)
		die("VIDIOC_STREAMON(OUTPUT)");

	for (unsigned int i = 0; i < out.count; i++)
		free_stack[free_n++] = i;

	while (next_frame < clip->count || (!stop_early && free_n < out.count) || !cap_ready) {
		struct v4l2_buffer buf;

		/* 有帧、有缓冲区、且在飞数没超限：填一帧入队 */
		if (free_n > 0 && next_frame < clip->count && inflight < (unsigned int)inflight_limit) {
			unsigned int index = free_stack[--free_n];
			const struct frame *frame = &clip->frames[next_frame];
			size_t capacity = out.planes[index][0].len;

			if (frame->len > capacity) {
				fprintf(stderr, "错误: 帧 %u 长 %zu 超过缓冲区 %zu\n",
					next_frame, frame->len, capacity);
				exit(2);
			}
			memcpy(out.planes[index][0].addr, frame->data, frame->len);
			queue_buffer(fd, out_type, index, frame->len,
				     stamp_ts ? (long)next_frame : -1);
			stats.fed++;
			next_frame++;
			inflight++;
			if (feed_delay_ms)
				pump_for(fd, &cap, &stats, &cap_ready, feed_delay_ms);
			continue;
		}

		/* 没有可入队的帧：等固件回缓冲区或事件 */
		{
			int timeout = cap_ready ? FEED_TIMEOUT_MS : CONFIG_TIMEOUT_MS;
			short revents = wait_events(fd, POLLIN | POLLOUT | POLLPRI, timeout);

			if (!revents) {
				stats.timed_out = true;
				break;
			}
			if (revents & POLLPRI) {
				if (drain_events(fd, &stats) && !cap_ready) {
					configure_capture(fd, &cap);
					cap_ready = true;
				}
			}
			/* OUTPUT 队列完成时报 POLLOUT，CAPTURE 队列完成时报 POLLIN */
			if (cap_ready && (revents & POLLIN)) {
				while (collect_capture(fd, &cap, &buf, planes, &stats, true))
					;
			}
			if (revents & POLLOUT) {
				if (dequeue(fd, out_type, &buf, planes)) {
					free_stack[free_n++] = buf.index;
					if (inflight)
						inflight--;
				}
			}
			if (queue_broken)
				break;
		}
	}

	if (!cap_ready)
		stats.timed_out = true;

	/* drain：STOP 让驱动向固件发一帧带 EOS 标记的空输入。
	 * --no-stop 跳过这一步，用来分辨「断言来自 EOS 处理」还是「断言来自 teardown」：
	 * 不发 EOS 时拿不到 LAST，只能看固件日志。
	 */
	if (stop_delay_ms && cap_ready) {
		printf("STOP 前停住 %u ms\n", stop_delay_ms);
		mark("STOP 前停住 %u ms", stop_delay_ms);
		pump_for(fd, &cap, &stats, &cap_ready, stop_delay_ms);
	}

	if (!skip_stop) {
		struct v4l2_decoder_cmd cmd = {
			.cmd = V4L2_DEC_CMD_STOP,
		};

		if (xioctl(fd, VIDIOC_DECODER_CMD, &cmd) < 0)
			die("VIDIOC_DECODER_CMD(STOP)");
		mark("STOP 已发出");
	}

	drain_deadline = now_ms() + DRAIN_TIMEOUT_MS;

	while (cap_ready && now_ms() < drain_deadline) {
		struct v4l2_buffer buf;
		int slice = 200;
		unsigned int got = 0;
		/* 只等 CAPTURE 与事件：OUTPUT 队列空着时 vb2 会持续报 POLLOUT，
		 * 把空闲计时不停清零，drain 就永远退不出来。
		 */
		short revents = wait_events(fd, POLLIN | POLLPRI, slice);

		if (revents & POLLPRI)
			drain_events(fd, &stats);
		if (revents & POLLIN) {
			while (collect_capture(fd, &cap, &buf, planes, &stats, false))
				got++;
		}
		/* 有新帧回来就续期，直到 DRAIN_TIMEOUT_MS 内安静下来 */
		if (got)
			drain_deadline = now_ms() + DRAIN_TIMEOUT_MS;
		if (stats.last || queue_broken)
			break;
	}
	if (!stats.last)
		stats.timed_out = true;

	mark("drain 结束（LAST %u）", stats.last);

	/* 把带 LAST 的缓冲区还回队列，看固件会不会收下它（会的话手里的 YUV 片数就平衡了） */
	if (requeue_last && last_buf_index >= 0) {
		struct v4l2_buffer buf;
		unsigned int got = 0;

		mark("还队 LAST 缓冲区 #%d", last_buf_index);
		queue_buffer(fd, cap_type, (unsigned int)last_buf_index, 0, -1);
		for (int waited = 0; waited < 1000; waited += 50) {
			short revents = wait_events(fd, POLLIN | POLLPRI, 50);

			if (revents & POLLPRI)
				drain_events(fd, &stats);
			if (revents & POLLIN) {
				while (collect_capture(fd, &cap, &buf, planes, &stats, false))
					got++;
				if (got)
					break;
			}
		}
		mark("还队后收到 %u 片", got);
		printf("还队 LAST 缓冲区后收到 %u 片\n", got);
	}

	/* 收尾前停住：固件若在这段时间里断言，说明触发点是 EOS 处理本身 */
	if (linger_ms) {
		printf("停住 %u ms 后再收尾\n", linger_ms);
		mark("停住 %u ms", linger_ms);
		usleep(linger_ms * 1000);
	}

	if (cap.streamed) {
		mark("STREAMOFF(CAPTURE) 前");
		xioctl(fd, VIDIOC_STREAMOFF, &cap_type);
		mark("STREAMOFF(CAPTURE) 返回");
	}
	mark("STREAMOFF(OUTPUT) 前");
	xioctl(fd, VIDIOC_STREAMOFF, &out_type);
	mark("STREAMOFF(OUTPUT) 返回");

	return stats;
}

int main(int argc, char **argv)
{
	const char *device = NULL;
	const char *codec = NULL;
	const char *input = NULL;
	unsigned int loops = 3;
	bool kmsg = false;
	unsigned int width = 1920;
	unsigned int height = 1080;
	bool split = false;
	const char *dump_path = NULL;
	struct clip clip = { 0 };
	int failures = 0;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--device") && i + 1 < argc)
			device = argv[++i];
		else if (!strcmp(argv[i], "--codec") && i + 1 < argc)
			codec = argv[++i];
		else if (!strcmp(argv[i], "--input") && i + 1 < argc)
			input = argv[++i];
		else if (!strcmp(argv[i], "--loops") && i + 1 < argc)
			loops = (unsigned int)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--width") && i + 1 < argc)
			width = (unsigned int)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--height") && i + 1 < argc)
			height = (unsigned int)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--split-params"))
			split = true;
		else if (!strcmp(argv[i], "--inflight") && i + 1 < argc)
			inflight_limit = (int)strtol(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--dump") && i + 1 < argc)
			dump_path = argv[++i];
		else if (!strcmp(argv[i], "--no-stop"))
			skip_stop = true;
		else if (!strcmp(argv[i], "--linger") && i + 1 < argc)
			linger_ms = (unsigned int)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--kmsg"))
			kmsg = true;
		else if (!strcmp(argv[i], "--requeue-last"))
			requeue_last = true;
		else if (!strcmp(argv[i], "--ts"))
			stamp_ts = true;
		else if (!strcmp(argv[i], "--feed-delay") && i + 1 < argc)
			feed_delay_ms = (unsigned int)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--stop-delay") && i + 1 < argc)
			stop_delay_ms = (unsigned int)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--stop-early"))
			stop_early = true;
		else {
			fprintf(stderr,
				"用法: %s --codec h264|hevc|vp9 --input FILE [--device NODE] "
				"[--width N --height N] [--loops N] [--inflight N] [--dump FILE] "
				"[--split-params] [--no-stop] [--linger MS] [--kmsg] [--requeue-last] "
				"[--ts] [--feed-delay MS] [--stop-delay MS] [--stop-early]\n",
				argv[0]);
			return 2;
		}
	}
	if (!codec || !input || loops == 0) {
		fprintf(stderr, "错误: 需要 --codec 与 --input\n");
		return 2;
	}

	clip_load(&clip, input);
	if (strcmp(codec, "vp9") == 0)
		ivf_frames(&clip, &width, &height);
	else
		annexb_frames(&clip, strcmp(codec, "hevc") == 0);
	if (split) {
		if (strcmp(codec, "vp9") == 0)
			fprintf(stderr, "错误: --split-params 只适用于 Annex-B 码流\n");
		else if (split_params(&clip, strcmp(codec, "hevc") == 0))
			printf("参数集单独作为首缓冲：%zu 字节\n", clip.frames[0].len);
		else
			printf("首帧没有可拆出的参数集，按原样送入\n");
	}
	if (clip.count == 0) {
		fprintf(stderr, "错误: 没切出任何帧\n");
		return 2;
	}
	printf("码流 %s：%u 帧，按 %ux%u 配置\n", input, clip.count, width, height);

	if (dump_path) {
		dump_file = fopen(dump_path, "wb");
		if (!dump_file)
			die(dump_path);
	}

	if (kmsg) {
		kmsg_fd = open("/dev/kmsg", O_WRONLY);
		if (kmsg_fd < 0)
			die("/dev/kmsg");
	}

	for (unsigned int round = 1; round <= loops; round++) {
		struct stats stats;
		int fd = open_decoder(device);

		mark("打开 %s 完成，开始第 %u 轮", codec, round);
		stats = run_session(fd, &clip, codec_pixelformat(codec), width, height);
		mark("STREAMOFF 完成，准备 close");
		close(fd);
		mark("close 完成");

		printf("轮 %u: 送入 %u，完成 %u，ERROR %u，LAST %u，EOS 事件 %u，SOURCE_CHANGE %u%s\n",
		       round, stats.fed, stats.done, stats.errors, stats.last,
		       stats.eos_event, stats.resets,
		       stats.timed_out ? "（超时）" : "");
		if (dump_file)
			printf("  落盘 %u 帧\n", stats.dumped);
		if (stats.last == 0 || stats.errors != 0)
			failures++;
	}

	if (dump_file && fclose(dump_file) != 0)
		die(dump_path);

	if (failures) {
		printf("结论: %u 轮未通过\n", failures);
		return 1;
	}
	printf("结论: 全部通过\n");
	return 0;
}
