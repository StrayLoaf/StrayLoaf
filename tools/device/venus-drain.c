// SPDX-License-Identifier: GPL-3.0-or-later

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

#define MAX_BUFS 32
#define OUT_BUFS 32
#define CAP_BUFS 32
#define DRAIN_TIMEOUT_MS 5000
#define FEED_TIMEOUT_MS 5000
#define DEFAULT_INFLIGHT 8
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

static unsigned int linger_ms;

static int kmsg_fd = -1;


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
	if (hevc)
		type = (nal[0] >> 1) & 0x3f;
	else
		type = nal[0] & 0x1f;

	if (hevc)
		return type <= 31;
	return type >= 1 && type <= 5;
}

static bool nal_starts_picture(const uint8_t *nal, size_t len, int hevc)
{
	if (hevc)
		return len > 2 && (nal[2] & 0x80);
	return len > 1 && (nal[1] & 0x80);
}

static void annexb_frames(struct clip *clip, int hevc)
{
	size_t pos = 0;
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

	if (!cur_has_vcl && clip->count > 0) {
		clip->frames[clip->count - 1].len =
			clip->size - (size_t)(clip->frames[clip->count - 1].data - clip->data);
		return;
	}
	clip_push(clip, cur_start, clip->size - cur_start);
}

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
	if (header.width && header.height) {
		*width = header.width;
		*height = header.height;
	}
	pos = header.header_len;
	while (pos + 12 <= clip->size) {
		uint32_t len = le32(clip->data + pos);

		if (pos + 12 + len > clip->size)
			break;
		clip_push(clip, pos + 12, len);
		pos += 12 + len;
	}
}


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

static FILE *dump_file;

static bool queue_broken;

static int inflight_limit = DEFAULT_INFLIGHT;

static bool skip_stop;

static bool requeue_last;
static int last_buf_index = -1;

static bool stamp_ts;

static unsigned int feed_delay_ms;

static unsigned int stop_delay_ms;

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
	if ((buf->flags & V4L2_BUF_FLAG_ERROR) && !(buf->flags & V4L2_BUF_FLAG_LAST))
		stats->errors++;

	if (dump_file && planes[0].bytesused && buf->index < cap->count) {
		fwrite(cap->planes[buf->index][0].addr, 1, planes[0].bytesused, dump_file);
		stats->dumped++;
	}

	if (requeue)
		queue_buffer(fd, cap_type, buf->index, planes[0].length, -1);
	return true;
}

static void configure_capture(int fd, struct queue *cap);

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
		short revents = wait_events(fd, POLLIN | POLLPRI, slice);

		if (revents & POLLPRI)
			drain_events(fd, &stats);
		if (revents & POLLIN) {
			while (collect_capture(fd, &cap, &buf, planes, &stats, false))
				got++;
		}
		if (got)
			drain_deadline = now_ms() + DRAIN_TIMEOUT_MS;
		if (stats.last || queue_broken)
			break;
	}
	if (!stats.last)
		stats.timed_out = true;

	mark("drain 结束（LAST %u）", stats.last);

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
