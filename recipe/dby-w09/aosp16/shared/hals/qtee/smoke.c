// SPDX-License-Identifier: GPL-2.0-only
/*
 * qtee-smoke：/dev/qseecom 的原始请求探针。
 *
 * 目的在于把「命令字 + 参数」原样交给 TA，观察两件事：
 *   1. TA 是否接受某个命令，应答头几个字是什么；
 *   2. TA 在处理过程中是否通过监听者机制向用户态要安全存储服务（ssd/rpmb）。
 *
 * 运行方式有两种：
 *   - 作为首阶段 init 之前的 PID 1（内核命令行 rdinit=/qtee-smoke）：不需要
 *     Android 用户空间、SELinux 与 adbd，改探测脚本只需重打包 FIT，一次往返
 *     一两分钟。这种方式下没有人调用 init 的 LoadKernelModules()，UFS 又是
 *     模块，因此探针自己按 modules.load 装载一遍，见 modprobe.c。日志写
 *     /dev/kmsg，由 rawdump_log 写入 rawdump 分区。
 *   - 在已启动的终端里直接执行：DEV_QSEECOM 可用时即可，不挂载任何文件系统。
 *
 * 探测脚本（默认 /qtee-cmds.txt，可用 --script 指定）每行一条：
 *
 *   app <名字>                               按名字查询 app id
 *   listener <id> [sb大小] [observe|ssd-ro:<设备>|ssd-rw:<设备>]
 *                                            注册监听者，默认 20480 字节、只观察
 *   probe <名字> <十六进制字...>             发送一次请求，字按小端字节序发出
 *   raw <名字> <十六进制字节串>             发送一次请求，两字符一字节，字数不限
 *   sweep <版本表> : <补丁表>                按网格尝试 0x116 配置，值用十进制或 0x 前缀
 *   prngclk on|off|status                    让 HLOS 持有或释放 PRNG 的 AHB 时钟，
 *                                            并返回时钟与 PRNG 状态寄存器
 *   clk                                      只输出 clk_summary 里 PRNG/CE 相关行，
 *                                            不获取时钟句柄，用来对照句柄本身的影响
 *   mmio read <地址>...                      经 /dev/mem 读取物理地址，十六进制
 *   mmio write|or|and <地址> <值>            写、置位、清位，先读回旧值再写入
 *   ls <目录> [筛选词]                       列出目录项，可选按子串过滤
 *   cat <文件>                               逐行输出文本文件内容
 *   link <路径>                              输出符号链接的目标
 *   action halt|poweroff|reboot|exec-init    探测结束后的动作，默认 halt
 *
 * probe 的字列表里可以写 ?v 与 ?p，分别引用 sweep 命中的版本号与补丁级别；没有
 * 命中时这两项按 0 发出。
 *
 * 监听者默认只把请求写入日志。time 按 TZ 时间服务的协议（监听者 id 0xb）
 * 用用户态时钟应答 UTC 请求；ssd-ro / ssd-rw 按 libssd 的帧格式访问 ssd 分区
 * 开头的 8 KiB（0x202 读、0x203 写），只读模式下写请求按失败应答。开放写之前
 * 先执行 just backup-ssd 留一份分区镜像，试错之后可以 edl w ssd 原样写回。
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <linux/qcom_qseecom.h>

#include "devnode.h"
#include "modprobe.h"
#include "qseecom_client.h"

#define DEV_QSEECOM "/dev/qseecom"
#define DEFAULT_SCRIPT "/qtee-cmds.txt"
#define REQ_MAX (64 * 1024)
#define RSP_MAX (64 * 1024)
#define LISTENER_MAX 16
#define SSD_SECTOR 0x2000 /* libssd 固定读写的分区长度：8 KiB */
/* TZ 日志缓冲的上限：旧版 1 MiB、新版 128 KiB，按较大者取值 */
#define TZLOG_MAX (1024 * 1024)
/* 可打印片段的最短长度，用来滤掉二进制区的单字节碎片 */
#define TZLOG_MIN_RUN 5

enum listener_mode {
	LISTENER_OBSERVE,
	LISTENER_TIME,   /* 按时间服务协议应答 UTC 请求 */
	LISTENER_SSD_RO, /* 只应答读请求，写请求按失败应答 */
	LISTENER_SSD_RW, /* 读写都写入分区 */
};

struct listener {
	struct qseecom *q;
	uint32_t id;
	uint32_t sb_size;
	enum listener_mode mode;
	const char *ssd_path;
	pthread_t thread;
	uint32_t served;
};

struct probe_ctx {
	struct qseecom q;
	uint32_t app_id;
	struct listener listeners[LISTENER_MAX];
	int listener_count;
};

static int kmsg_fd = -1;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
/* 只解析脚本、输出将要发送的字节，不访问 /dev/qseecom；主机上验证脚本用 */
static bool dry_run;

/* sweep 命中的配置值：0x116 一旦被接受，后续请求直接引用这两个数 */
static uint32_t swept_os_version;
static uint32_t swept_patch_level;
static bool swept_ok;

/* 写入 /dev/kmsg。kmsg 每条记录要求以 level 前缀开头，6 表示 info。 */
static void log_line(const char *line)
{
	char record[1024];
	int n;

	pthread_mutex_lock(&log_lock);
	n = snprintf(record, sizeof(record), "<6>qtee: %s\n", line);
	if (n > (int)sizeof(record))
		n = sizeof(record);
	if (kmsg_fd >= 0)
		write(kmsg_fd, record, n);
	else
		write(2, record + 3, n - 3);
	pthread_mutex_unlock(&log_lock);
}

static void klogf(const char *fmt, ...)
{
	char line[900];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	log_line(line);
}

static uint32_t rd32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static void wr32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

/*
 * 把一段缓冲区按 32 位字写入日志。max_words 限制篇幅：应答缓冲区整块是 64 KiB，
 * 全部输出会占满内核环形缓冲区，因此只输出有意义的头部。
 */
static void log_words(const char *label, const uint8_t *buf, uint32_t len,
		      uint32_t max_words)
{
	uint32_t words = len / 4;
	uint32_t limit = words < max_words ? words : max_words;
	char line[240];
	int n;
	uint32_t i;

	n = snprintf(line, sizeof(line), "%s: %u 字节 %u 字", label, len, words);
	for (i = 0; i < limit; i++) {
		if (i % 8 == 0) {
			log_line(line);
			n = snprintf(line, sizeof(line), "%s[%u]", label, i);
		}
		n += snprintf(line + n, sizeof(line) - n, " %08x", rd32(buf + i * 4));
	}
	log_line(line);
}

/*
 * SSD 监听者：按 libssd 的帧格式应答。请求为 {cmd, ?} 加 8 KiB 数据，0x202 读、
 * 0x203 写；分区只有一个 8 KiB 块，偏移恒为 0。应答为 {cmd, 0, 长度} 加数据，
 * 出错时第二个字写入 libssd 用的错误码（读 3、写 2）。
 *
 * 写方向默认不开放：只读模式（ssd-ro）下写请求按失败应答。开放写之前先执行
 * just backup-ssd，协议试错之后可以 edl w ssd 原样写回。
 */
static bool serve_ssd(struct listener *lstnr, const uint8_t *req,
		      uint32_t req_len, uint8_t *rsp, uint32_t *rsp_len)
{
	static uint8_t write_buf[SSD_SECTOR];
	static uint8_t check_buf[SSD_SECTOR];
	uint32_t cmd = rd32(req);
	bool is_write;
	int fd;
	ssize_t got;

	if (req_len < 4)
		return false;
	if (cmd != 0x202 && cmd != 0x203)
		return false;

	is_write = cmd == 0x203;
	if (req_len < 8 + (is_write ? SSD_SECTOR : 0))
		return false;
	if (is_write && lstnr->mode != LISTENER_SSD_RW) {
		klogf("listener %u: 写请求被拒（只读模式）", lstnr->id);
		return false;
	}

	/* 首阶段没有 ueventd，分区节点需要自行创建；失败后仍尝试 open */
	devnode_ensure(lstnr->ssd_path);
	fd = open(lstnr->ssd_path, (is_write ? O_RDWR : O_RDONLY) | O_CLOEXEC);
	if (fd < 0) {
		klogf("listener %u: 打不开 ssd 分区 %s：%s", lstnr->id,
		      lstnr->ssd_path, strerror(errno));
		return false;
	}

	if (is_write) {
		memcpy(write_buf, req + 8, SSD_SECTOR);
		log_words("写入数据", write_buf, SSD_SECTOR, 8);
		got = pwrite(fd, write_buf, SSD_SECTOR, 0);
		if (got != SSD_SECTOR) {
			klogf("listener %u: 写 ssd 分区失败：%s", lstnr->id,
			      got < 0 ? strerror(errno) : "短写");
			close(fd);
			return false;
		}
		/* 回读核对，确认 TA 读取到的是它自己写入的内容 */
		got = pread(fd, check_buf, SSD_SECTOR, 0);
		if (got != SSD_SECTOR || memcmp(check_buf, write_buf, SSD_SECTOR)) {
			klogf("listener %u: ssd 回读与写入不一致", lstnr->id);
			close(fd);
			return false;
		}
		wr32(rsp + 8, SSD_SECTOR);
		klogf("listener %u: 已写入并回读核对 8 KiB", lstnr->id);
	} else {
		got = pread(fd, rsp + 12, SSD_SECTOR, 0);
		if (got < 0) {
			klogf("listener %u: 读 ssd 分区失败：%s", lstnr->id,
			      strerror(errno));
			close(fd);
			return false;
		}
		wr32(rsp + 8, (uint32_t)got);
		log_words("读出数据", rsp + 12, (uint32_t)got, 8);
		*rsp_len = 12 + (uint32_t)got;
	}
	close(fd);

	memcpy(rsp, req, 4); /* 原样返回命令字 */
	wr32(rsp + 4, 0);
	if (is_write)
		*rsp_len = 12;
	return true;
}

/*
 * 时间服务监听者：协议取自 minkipc 的 listeners/libtimeservice。请求首字是命令
 * 号，应答覆盖同一块缓冲区，依次是命令号与结果字段。
 *
 * 0x302 / 0x305 返回 UTC：{cmd, tv_sec, tv_nsec, ret}，16 字节；
 * 0x303 返回本地时间：{cmd, 9 个 int32 字段, ret}，44 字节；
 * 0x304 返回毫秒：{cmd, unsigned long}，12 字节；
 * 其余命令按错误应答 {cmd, -1}，8 字节。
 */
static bool serve_time(struct listener *lstnr, const uint8_t *req,
		       uint32_t req_len, uint8_t *rsp, uint32_t *rsp_len)
{
	uint32_t cmd;
	struct timespec ts;

	if (req_len < 4)
		return false;
	cmd = rd32(req);
	memset(rsp, 0, 48);
	wr32(rsp, cmd);

	switch (cmd) {
	case 0x302:
	case 0x305:
		if (clock_gettime(CLOCK_REALTIME, &ts))
			return false;
		wr32(rsp + 4, (uint32_t)ts.tv_sec);
		wr32(rsp + 8, (uint32_t)ts.tv_nsec);
		*rsp_len = 16;
		break;
	case 0x303: {
		time_t sec = time(NULL);
		struct tm tm;

		if (!gmtime_r(&sec, &tm))
			return false;
		wr32(rsp + 4, (uint32_t)tm.tm_sec);
		wr32(rsp + 8, (uint32_t)tm.tm_min);
		wr32(rsp + 12, (uint32_t)tm.tm_hour);
		wr32(rsp + 16, (uint32_t)tm.tm_mday);
		wr32(rsp + 20, (uint32_t)tm.tm_mon);
		wr32(rsp + 24, (uint32_t)tm.tm_year);
		wr32(rsp + 28, (uint32_t)tm.tm_wday);
		wr32(rsp + 32, (uint32_t)tm.tm_yday);
		wr32(rsp + 36, (uint32_t)tm.tm_isdst);
		*rsp_len = 44;
		break;
	}
	case 0x304: {
		uint64_t ms;

		if (clock_gettime(CLOCK_REALTIME, &ts))
			return false;
		ms = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
		memcpy(rsp + 4, &ms, sizeof(ms));
		*rsp_len = 12;
		break;
	}
	case 0x306:
		*rsp_len = 8;
		break;
	default:
		wr32(rsp + 4, 0xffffffff);
		*rsp_len = 8;
		klogf("listener %u: 未知时间命令 0x%08x", lstnr->id, cmd);
		break;
	}
	return true;
}

static void *listener_thread(void *arg)
{
	struct listener *lstnr = arg;
	uint8_t *req = malloc(lstnr->sb_size);
	uint8_t *rsp = malloc(lstnr->sb_size + 12);
	uint32_t cmd;

	if (!req || !rsp) {
		klogf("listener %u: 缓冲区分配失败", lstnr->id);
		return NULL;
	}

	for (;;) {
		uint32_t req_len = lstnr->sb_size;
		uint32_t rsp_len = 0;
		uint32_t status = QSEECOM_LISTENER_STATUS_FAILURE;
		int ret;

		ret = qseecom_listener_recv(lstnr->q, lstnr->id, req, req_len,
					    &req_len);
		if (ret) {
			klogf("listener %u: 收请求失败：%s", lstnr->id,
			     strerror(-ret));
			if (ret == -ENODEV)
				break;
			continue;
		}

		lstnr->served++;
		cmd = req_len >= 4 ? rd32(req) : 0;
		klogf("listener %u: 第 %u 次请求 cmd=0x%08x", lstnr->id,
		     lstnr->served, cmd);
		log_words("请求", req, req_len < 64 ? req_len : 64, 16);

		if (lstnr->mode == LISTENER_TIME &&
		    serve_time(lstnr, req, req_len, rsp, &rsp_len))
			status = QSEECOM_LISTENER_STATUS_SUCCESS;
		if ((lstnr->mode == LISTENER_SSD_RO ||
		     lstnr->mode == LISTENER_SSD_RW) &&
		    serve_ssd(lstnr, req, req_len, rsp, &rsp_len))
			status = QSEECOM_LISTENER_STATUS_SUCCESS;

		ret = qseecom_listener_respond(lstnr->q, lstnr->id, rsp,
					       rsp_len, status);
		if (ret)
			klogf("listener %u: 交回应答失败：%s", lstnr->id,
			     strerror(-ret));
	}

	free(req);
	free(rsp);
	return NULL;
}

static int hex_words(const char *text, uint8_t *buf, uint32_t cap,
		     uint32_t *len)
{
	char *copy = strdup(text);
	char *save = NULL;
	char *tok;
	uint32_t words = 0;

	if (!copy)
		return -ENOMEM;

	for (tok = strtok_r(copy, " \t", &save); tok;
	     tok = strtok_r(NULL, " \t", &save)) {
		char *end = NULL;
		unsigned long v;

		/* ?v / ?p 引用 sweep 命中的版本号与补丁级别 */
		if (!strcmp(tok, "?v") || !strcmp(tok, "?p")) {
			v = tok[1] == 'v' ? swept_os_version : swept_patch_level;
		} else {
			errno = 0;
			v = strtoul(tok, &end, 16);
		}
		if (errno || (end && *end) || v > 0xfffffffful) {
			free(copy);
			return -EINVAL;
		}
		if ((words + 1) * 4 > cap) {
			free(copy);
			return -E2BIG;
		}
		wr32(buf + words * 4, (uint32_t)v);
		words++;
	}

	free(copy);
	*len = words * 4;
	return 0;
}

static int hex_digit(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/*
 * 按字节给请求：十六进制串两字符一字节，空白忽略。CBOR 一类报文的长度不
 * 一定是 4 的倍数，用字表达不了。
 */
static int hex_bytes(const char *text, uint8_t *buf, uint32_t cap,
		     uint32_t *len)
{
	uint32_t n = 0;
	int high = -1;

	for (; *text; text++) {
		int v;

		if (*text == ' ' || *text == '\t')
			continue;
		v = hex_digit(*text);
		if (v < 0)
			return -EINVAL;
		if (high < 0) {
			high = v;
			continue;
		}
		if (n >= cap)
			return -E2BIG;
		buf[n++] = (uint8_t)((high << 4) | v);
		high = -1;
	}

	if (high >= 0)
		return -EINVAL;	/* 半字节 */
	*len = n;
	return 0;
}

/*
 * 把准备好的字节串交给 TA 并记录应答。probe 与 raw 两种写法共用这一段，
 * 只差请求字节怎么生成。
 */
static void send_probe(struct probe_ctx *ctx, const char *name, uint8_t *req,
		       uint32_t req_len)
{
	static uint8_t rsp[RSP_MAX];
	struct qseecom_result result = {};
	int ret;

	if (!req_len) {
		klogf("probe %s: 没有命令字", name);
		return;
	}

	memset(rsp, 0, sizeof(rsp));
	klogf("probe %s: 发送 %u 字节，app id 0x%x", name, req_len, ctx->app_id);
	log_words("请求", req, req_len < 256 ? req_len : 256, 32);

	if (dry_run) {
		klogf("probe %s: dry-run，不发送", name);
		return;
	}

	ret = qseecom_send(&ctx->q, ctx->app_id, req, req_len, rsp, sizeof(rsp),
			   &result);
	if (ret) {
		klogf("probe %s: 发送失败：%s（内核日志另有 SCM 结果）", name,
		     strerror(-ret));
		return;
	}

	klogf("probe %s: TA 已应答，SCM result=%u resp_type=0x%llx data=0x%llx",
	     name, result.result, (unsigned long long)result.resp_type,
	     (unsigned long long)result.data);
	klogf("probe %s: 状态字 %d（0x%08x）", name, (int32_t)rd32(rsp),
	     rd32(rsp));
	log_words("应答", rsp, 64, 16);
}

static void run_probe(struct probe_ctx *ctx, const char *name,
		      const char *words_text)
{
	static uint8_t req[REQ_MAX];
	uint32_t req_len = 0;
	int ret;

	ret = hex_words(words_text, req, sizeof(req), &req_len);
	if (ret) {
		klogf("probe %s: 参数解析失败：%s", name, strerror(-ret));
		return;
	}
	send_probe(ctx, name, req, req_len);
}

/* 按字节给出请求：CBOR 这类不是 4 字节对齐的报文只能这么写 */
static void run_raw(struct probe_ctx *ctx, const char *name,
		    const char *bytes_text)
{
	static uint8_t req[REQ_MAX];
	uint32_t req_len = 0;
	int ret;

	ret = hex_bytes(bytes_text, req, sizeof(req), &req_len);
	if (ret) {
		klogf("raw %s: 字节串解析失败：%s", name, strerror(-ret));
		return;
	}
	send_probe(ctx, name, req, req_len);
}

/*
 * 按网格枚举 0x116 的 {OS_VERSION, OS_PATCHLEVEL}。TA 在 0x108 上返回 -64
 * （KM_ERROR_KEYMASTER_NOT_CONFIGURED）说明配置是一个独立的开关，而 0x116
 * 带两个标签时一律返回 -38，可能是值不符、也可能是请求还没被认。一次启动
 * 里把候选值扫一遍，比逐轮猜快得多：每一条只是已打开通道上的一次 app_send。
 *
 * 只把非 -38 的结果打进日志，否则一千条全是同一个错误码。状态 0 命中后立即
 * 停止网格，当前版本行剩余补丁与后续版本都不再发送。
 */
#define SWEEP_MAX_VALUES 64

static int parse_value_list(char *text, uint32_t *out, int cap)
{
	char *save = NULL;
	char *tok;
	int n = 0;

	for (tok = strtok_r(text, " \t", &save); tok;
	     tok = strtok_r(NULL, " \t", &save)) {
		char *end;
		unsigned long v;

		if (n >= cap)
			return -E2BIG;
		errno = 0;
		v = strtoul(tok, &end, 0);
		if (errno || *end || v > 0xfffffffful)
			return -EINVAL;
		out[n++] = (uint32_t)v;
	}

	return n;
}

static void run_sweep(struct probe_ctx *ctx, const char *text)
{
	uint32_t versions[SWEEP_MAX_VALUES];
	uint32_t patches[SWEEP_MAX_VALUES];
	static uint8_t rsp[RSP_MAX];
	struct qseecom_result result = {};
	char buf[1024];
	char *copy = strdup(text);
	char *colon;
	unsigned int total = 0, other = 0, printed = 0;
	int nv, np, i, j;

	if (!copy) {
		klogf("sweep: 内存不足");
		return;
	}
	colon = strchr(copy, ':');
	if (colon)
		*colon++ = '\0';
	nv = parse_value_list(copy, versions, SWEEP_MAX_VALUES);
	np = colon ? parse_value_list(colon, patches, SWEEP_MAX_VALUES) : -EINVAL;
	if (nv <= 0 || np <= 0) {
		klogf("sweep: 版本表或补丁表解析失败（缺冒号分隔？）");
		free(copy);
		return;
	}

	snprintf(buf, sizeof(buf),
		 "sweep: %d 个版本 × %d 个补丁，共 %d 组", nv, np, nv * np);
	klogf("%s", buf);

	for (i = 0; i < nv && !swept_ok; i++) {
		for (j = 0; j < np; j++) {
			uint32_t req[9] = {
				0x116, 0x0c, 2,
				0x300002c1, versions[i], 0,
				0x300002c2, patches[j], 0,
			};
			int32_t status;

			total++;
			memset(rsp, 0, sizeof(rsp));
			if (qseecom_send(&ctx->q, ctx->app_id, req, sizeof(req),
					 rsp, sizeof(rsp), &result)) {
				klogf("sweep: 版本 %u 补丁 %u 发送失败",
				      versions[i], patches[j]);
				continue;
			}
			status = (int32_t)rd32(rsp);
			if (status == -38)
				continue;
			if (status == 0) {
				swept_ok = true;
				swept_os_version = versions[i];
				swept_patch_level = patches[j];
			} else {
				other++;
			}
			if (printed++ < 20 || status == 0) {
				snprintf(buf, sizeof(buf),
					 "sweep: 版本 %u（0x%x）补丁 %u（0x%x）→ %d（0x%08x）",
					 versions[i], versions[i], patches[j],
					 patches[j], status, (uint32_t)status);
				klogf("%s", buf);
			}
			/* 命中即停止整个网格，后续版本行与当前行剩余补丁都不再发送 */
			if (status == 0)
				break;
		}
	}

	snprintf(buf, sizeof(buf),
		 "sweep: 共试 %u 组，非 -38 的 %u 组，%s", total, other,
		 swept_ok ? "已命中" : "未命中");
	klogf("%s", buf);
	free(copy);
}

static int register_listener(struct probe_ctx *ctx, uint32_t id,
			     uint32_t sb_size, enum listener_mode mode,
			     const char *ssd_path)
{
	struct listener *lstnr;
	int ret;

	if (ctx->listener_count >= LISTENER_MAX) {
		klogf("listener %u: 表已满，忽略", id);
		return -ENOSPC;
	}

	lstnr = &ctx->listeners[ctx->listener_count];
	memset(lstnr, 0, sizeof(*lstnr));
	lstnr->q = &ctx->q;
	lstnr->id = id;
	lstnr->sb_size = sb_size;
	lstnr->mode = mode;
	lstnr->ssd_path = ssd_path;

	ret = qseecom_listener_register(&ctx->q, id, sb_size);
	if (ret) {
		klogf("listener %u: 注册失败：%s", id, strerror(-ret));
		return ret;
	}

	ret = pthread_create(&lstnr->thread, NULL, listener_thread, lstnr);
	if (ret) {
		klogf("listener %u: 线程创建失败：%s", id, strerror(ret));
		qseecom_listener_deregister(&ctx->q, id);
		return -ret;
	}

	ctx->listener_count++;
	klogf("listener %u: 已注册，共享缓冲区 %u 字节，模式 %s", id, sb_size,
	      mode == LISTENER_SSD_RW ? "ssd-rw" :
	      mode == LISTENER_SSD_RO ? "ssd-ro" :
	      mode == LISTENER_TIME ? "time" : "observe");
	return 0;
}

/* 去掉行尾空白与换行；注释在调用前已截断 */
static void dump_tz_text(const char *label, const uint8_t *buf, uint32_t len)
{
	char line[800];
	char record[860];
	size_t n = 0;
	uint32_t i;

	for (i = 0; i <= len; i++) {
		uint8_t c = i < len ? buf[i] : 0;
		bool printable = c >= 0x20 && c < 0x7f;

		if (printable && c != 0) {
			if (n < sizeof(line) - 1) {
				line[n++] = c;
				continue;
			}
		}

		/* 片段终止：换行、不可打印字节或行满，够长就打出来 */
		if (n >= TZLOG_MIN_RUN) {
			line[n] = '\0';
			snprintf(record, sizeof(record), "%s: %s", label, line);
			log_line(record);
		}
		n = 0;
	}
}

static void run_tz_dump(struct probe_ctx *ctx, const char *label, bool diag)
{
	uint32_t copied = 0;
	uint32_t total = 0;
	uint8_t *buf;
	int ret;

	if (dry_run) {
		klogf("%s: dry-run，不读取", label);
		return;
	}

	buf = malloc(TZLOG_MAX);
	if (!buf) {
		klogf("%s: 缓冲区分配失败", label);
		return;
	}

	if (diag)
		ret = qseecom_tzdiag(&ctx->q, buf, TZLOG_MAX, &copied, &total);
	else
		ret = qseecom_tzlog(&ctx->q, buf, TZLOG_MAX, &copied, &total);
	if (ret) {
		klogf("%s: 读取失败：%s", label, strerror(-ret));
		free(buf);
		return;
	}

	klogf("%s: 区域 %u 字节，读回 %u 字节", label, total, copied);
	/* 头部是 TZ 侧的写指针与各表偏移，全零说明 TZ 一个字也没写进来 */
	log_words(label, buf, 32, 8);
	dump_tz_text(label, buf, copied);
	free(buf);
}

static void trim_line(char *line)
{
	size_t n = strlen(line);

	while (n && (line[n - 1] == '\r' || line[n - 1] == '\n' ||
		     line[n - 1] == ' ' || line[n - 1] == '\t'))
		line[--n] = '\0';
}

/*
 * 把连续的空格压成一个：clk_summary 按列对齐，原样打进日志会带一大段空白。
 */
static void squeeze_spaces(char *s)
{
	char *out = s;
	bool space = false;

	for (; *s; s++) {
		if (*s == ' ' || *s == '\t') {
			if (space)
				continue;
			space = true;
			*out++ = ' ';
		} else {
			space = false;
			*out++ = *s;
		}
	}
	*out = '\0';
}

/*
 * 把 clk_summary 里与 PRNG、CE 相关的行打进日志，并带上前面几行做上下文。
 *
 * TZ 的使能失败发生在 gcc_prng_ahb_clk 上（tz.img 的 0x1c05495c），而
 * HLOS 侧同一颗时钟的 enable_cnt、父时钟与消费者只能从 clk 框架看到。clk_summary
 * 是深度优先输出，父时钟就在命中行的前面几行里，所以把前四行一并打出。
 * debugfs 在首阶段没挂，这里自己挂一份；已经挂过就按 EBUSY 忽略。
 */
#define CLK_CTX 4

static void dump_clk_summary(const char *label)
{
	static const char *const keys[] = { "prng", "ce1", "ce_cnoc" };
	char ctx[CLK_CTX][512];
	unsigned int ctx_n = 0;
	unsigned int hits = 0;
	char line[512];
	FILE *fp;
	size_t i;

	mkdir("/sys/kernel/debug", 0755);
	if (mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL) &&
	    errno != EBUSY) {
		klogf("%s: debugfs 挂载失败：%s", label, strerror(errno));
		return;
	}

	fp = fopen("/sys/kernel/debug/clk/clk_summary", "r");
	if (!fp) {
		klogf("%s: clk_summary 打不开：%s", label, strerror(errno));
		return;
	}

	while (fgets(line, sizeof(line), fp)) {
		bool hit = false;

		trim_line(line);
		for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
			if (strstr(line, keys[i])) {
				hit = true;
				break;
			}
		}

		if (hit) {
			unsigned int j;

			for (j = 0; j < ctx_n; j++) {
				squeeze_spaces(ctx[j]);
				klogf("%s: 上下文 %s", label, ctx[j]);
			}
			squeeze_spaces(line);
			klogf("%s: %s", label, line);
			hits++;
		}

		memmove(ctx[0], ctx[1], sizeof(ctx[0]) * (CLK_CTX - 1));
		snprintf(ctx[CLK_CTX - 1], sizeof(ctx[0]), "%s", line);
		if (ctx_n < CLK_CTX)
			ctx_n++;
	}
	fclose(fp);

	if (!hits)
		klogf("%s: clk_summary 没有 prng/ce 条目", label);
}

/*
 * PRNG 时钟探测：on 让内核驱动持有 gcc_prng_ahb_clk，off 放开，status 只看。
 * 每次调用都打回时钟使能结果、频率、PRNG 状态寄存器与 clk_summary 片段。
 *
 * 脚本开头的几条指令可能早于后台线程把 GCC 模块装完，那时内核取不到时钟
 * 句柄（-ENODEV 或 -EPROBE_DEFER，即 517），因此这里按半秒一轮重试。
 */
#define PRNGCLK_ATTEMPTS	10
#define PRNGCLK_RETRY_US	500000
#define PRNGCLK_EPROBE_DEFER	517

static void run_prng_clk(struct probe_ctx *ctx, const char *op_text,
			 uint32_t lineno)
{
	struct qseecm_prng_clk info;
	uint32_t op;
	int ret;
	int attempt;

	if (!strcmp(op_text, "on"))
		op = QSEECOM_PRNG_CLK_ENABLE;
	else if (!strcmp(op_text, "off"))
		op = QSEECOM_PRNG_CLK_RELEASE;
	else if (!strcmp(op_text, "status"))
		op = QSEECOM_PRNG_CLK_STATUS;
	else {
		klogf("脚本第 %u 行：prngclk 的操作只能是 on/off/status", lineno);
		return;
	}

	if (dry_run) {
		klogf("prngclk %s：dry-run，不调用", op_text);
		return;
	}

	for (attempt = 1;; attempt++) {
		ret = qseecom_prng_clk(&ctx->q, op, &info);
		if (ret) {
			klogf("prngclk %s：调用失败：%s", op_text, strerror(-ret));
			return;
		}
		if (!info.ret)
			break;
		if (attempt >= PRNGCLK_ATTEMPTS ||
		    (info.ret != -ENODEV &&
		     info.ret != -PRNGCLK_EPROBE_DEFER))
			break;
		klogf("prngclk %s：第 %d 次未就绪（%d），等待时钟提供者",
		      op_text, attempt, info.ret);
		usleep(PRNGCLK_RETRY_US);
	}

	klogf("prngclk %s：ret %d，clk_ret %d，hold %u，rate %u Hz，flags 0x%x，status 0x%08x，data 0x%08x",
	      op_text, info.ret, info.clk_ret, info.hold, info.rate_hz,
	      info.flags, info.status, info.data);
	dump_clk_summary("prngclk");
}

/*
 * MMIO 探测：经 /dev/mem 直接读写物理地址（内核需要 CONFIG_DEVMEM）。
 *
 * 本轮只为 TZ 的 CE1 随机数准备。tz.img 的时钟表里 gcc_prng_ahb_clk 的投票
 * 寄存器记的是 0x153024 第 13 位、halt 状态读的是 0x134004 第 31 位，而内核的
 * gcc-sm8250 驱动投票写的是 0x152000 第 13 位，两者相差 0x1024。哪个寄存器
 * 真的在控制这颗时钟、TZ 到底有没有写自己那一份，只能从硬件上读回来判定。
 *
 * 每次访问映射一页：探测一轮只有十几次读写，不值得做地址缓存。
 */
#define DEV_MEM "/dev/mem"
#define MMIO_PAGE 0x1000

enum mmio_op {
	MMIO_READ,
	MMIO_WRITE,
	MMIO_OR,
	MMIO_AND,
};

static int mmio_do(uint32_t addr, enum mmio_op op, uint32_t arg,
		   uint32_t *before, uint32_t *after)
{
	volatile uint32_t *p;
	void *map;
	int fd;
	int ret = 0;

	devnode_ensure(DEV_MEM);
	fd = open(DEV_MEM, O_RDWR | O_SYNC | O_CLOEXEC);
	if (fd < 0)
		return -errno;

	map = mmap(NULL, MMIO_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		   addr & ~(MMIO_PAGE - 1));
	if (map == MAP_FAILED) {
		ret = -errno;
		close(fd);
		return ret;
	}

	p = (volatile uint32_t *)((char *)map + (addr & (MMIO_PAGE - 1)));
	*before = *p;
	switch (op) {
	case MMIO_READ:
		break;
	case MMIO_WRITE:
		*p = arg;
		break;
	case MMIO_OR:
		*p = *before | arg;
		break;
	case MMIO_AND:
		*p = *before & arg;
		break;
	}
	/*
	 * /dev/mem 的映射属性是 Normal-NC，写入与随后的读回可能被重排；
	 * 加一道全屏障，保证日志里回的 after 是写完之后的寄存器值。
	 */
	__sync_synchronize();
	*after = *p;

	munmap(map, MMIO_PAGE);
	close(fd);
	return ret;
}

static void run_mmio(char *rest, uint32_t lineno)
{
	static const struct {
		const char *name;
		enum mmio_op op;
	} ops[] = {
		{ "read", MMIO_READ },
		{ "write", MMIO_WRITE },
		{ "or", MMIO_OR },
		{ "and", MMIO_AND },
	};
	char *save = NULL;
	char *op_text = strtok_r(rest, " \t", &save);
	char *arg_text;
	uint32_t before, after;
	enum mmio_op op = MMIO_READ;
	size_t i;

	if (!op_text) {
		klogf("脚本第 %u 行：mmio 缺操作", lineno);
		return;
	}

	for (i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
		if (!strcmp(op_text, ops[i].name)) {
			op = ops[i].op;
			break;
		}
	}
	if (i == sizeof(ops) / sizeof(ops[0])) {
		klogf("脚本第 %u 行：mmio 的操作只能是 read/write/or/and",
		      lineno);
		return;
	}

	/*
	 * read 可以一次给多个地址（便于把相邻的寄存器放在一行里对照），
	 * write/or/and 只接一个地址和一个值。
	 */
	if (op == MMIO_READ) {
		if (!save || !*save) {
			klogf("脚本第 %u 行：mmio read 缺地址", lineno);
			return;
		}
		for (arg_text = strtok_r(NULL, " \t", &save); arg_text;
		     arg_text = strtok_r(NULL, " \t", &save)) {
			uint32_t addr = strtoul(arg_text, NULL, 16);

			if (dry_run) {
				klogf("mmio read %08x：dry-run，不访问", addr);
				continue;
			}
			if (mmio_do(addr, MMIO_READ, 0, &before, &after)) {
				klogf("mmio read %08x：访问失败：%s", addr,
				      strerror(errno));
				continue;
			}
			klogf("mmio read %08x：%08x", addr, before);
		}
		return;
	}

	if (!save || !*save) {
		klogf("脚本第 %u 行：mmio %s 缺值", lineno, op_text);
		return;
	}
	arg_text = strtok_r(NULL, " \t", &save);
	if (arg_text) {
		uint32_t addr = strtoul(arg_text, NULL, 16);
		uint32_t value = strtoul(save, NULL, 16);

		if (dry_run) {
			klogf("mmio %s %08x %08x：dry-run，不访问", op_text,
			      addr, value);
			return;
		}
		if (mmio_do(addr, op, value, &before, &after)) {
			klogf("mmio %s %08x：访问失败：%s", op_text, addr,
			      strerror(errno));
			return;
		}
		klogf("mmio %s %08x %08x：%08x -> %08x", op_text, addr, value,
		      before, after);
		return;
	}

	klogf("脚本第 %u 行：mmio %s 缺地址", lineno, op_text);
}

/* 列目录，可选只保留名字里含筛选词的项；用来确认 rng 设备与驱动绑定情况。 */
static void run_ls(const char *dir, const char *filter, uint32_t lineno)
{
	struct dirent *de;
	unsigned int hits = 0;
	DIR *d;

	if (dry_run) {
		klogf("ls %s：dry-run，不列目录", dir);
		return;
	}

	d = opendir(dir);
	if (!d) {
		klogf("脚本第 %u 行：ls %s 失败：%s", lineno, dir, strerror(errno));
		return;
	}
	while ((de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;
		if (filter && *filter && !strstr(de->d_name, filter))
			continue;
		klogf("ls %s：%s", dir, de->d_name);
		hits++;
	}
	closedir(d);
	if (!hits)
		klogf("ls %s：没有匹配项", dir);
}

/* 逐行打出文本文件的内容，用来读 sysfs 与 debugfs 的状态文件。 */
static void run_cat(const char *path, uint32_t lineno)
{
	char line[512];
	unsigned int hits = 0;
	FILE *fp;

	if (dry_run) {
		klogf("cat %s：dry-run，不读文件", path);
		return;
	}

	fp = fopen(path, "r");
	if (!fp) {
		klogf("脚本第 %u 行：cat %s 失败：%s", lineno, path,
		      strerror(errno));
		return;
	}
	while (fgets(line, sizeof(line), fp)) {
		trim_line(line);
		klogf("cat %s：%s", path, line);
		hits++;
	}
	fclose(fp);
	if (!hits)
		klogf("cat %s：文件为空", path);
}

/* 打出一符号链接的目标，用来看设备与驱动的绑定。 */
static void run_link(const char *path, uint32_t lineno)
{
	char target[PATH_MAX];
	ssize_t n;

	if (dry_run) {
		klogf("link %s：dry-run，不读链接", path);
		return;
	}

	n = readlink(path, target, sizeof(target) - 1);
	if (n < 0) {
		klogf("脚本第 %u 行：link %s 失败：%s", lineno, path,
		      strerror(errno));
		return;
	}
	target[n] = '\0';
	klogf("link %s -> %s", path, target);
}

static void run_line(struct probe_ctx *ctx, char *line, uint32_t lineno,
		     const char **action)
{
	char *save = NULL;
	char *verb = strtok_r(line, " \t", &save);
	char *arg;

	if (!verb)
		return;

	if (!strcmp(verb, "app")) {
		const char *name = strtok_r(NULL, " \t", &save);
		int ret;

		if (!name) {
			klogf("脚本第 %u 行：app 缺名字", lineno);
			return;
		}
		if (dry_run) {
			klogf("app %s：dry-run，不查询", name);
			ctx->app_id = 1;
			return;
		}
		ret = qseecom_lookup(&ctx->q, name, &ctx->app_id);
		if (ret) {
			klogf("app %s：查询失败：%s（内核 lookup 日志另有结果）",
			     name, strerror(-ret));
			return;
		}
		klogf("app %s：id 0x%x", name, ctx->app_id);
		return;
	}

	if (!strcmp(verb, "listener")) {
		const char *id_text = strtok_r(NULL, " \t", &save);
		const char *size_text = strtok_r(NULL, " \t", &save);
		const char *mode_text = strtok_r(NULL, " \t", &save);
		enum listener_mode mode = LISTENER_OBSERVE;
		const char *ssd_path = NULL;
		uint32_t id;
		uint32_t sb_size = 0x5000;

		if (!id_text) {
			klogf("脚本第 %u 行：listener 缺 id", lineno);
			return;
		}
		id = strtoul(id_text, NULL, 0);

		/*
		 * 第二列可以省略：写成 observe / ssd-ro:<设备> 时它就是模式列，
		 * 共享缓冲区取默认值。
		 */
		if (size_text && (!strcmp(size_text, "observe") ||
				  !strcmp(size_text, "time") ||
				  !strncmp(size_text, "ssd-ro", 6) ||
				  !strncmp(size_text, "ssd-rw", 6))) {
			mode_text = size_text;
		} else if (size_text) {
			sb_size = strtoul(size_text, NULL, 0);
		}

		if (mode_text && !strcmp(mode_text, "time")) {
			mode = LISTENER_TIME;
		} else if (mode_text && (!strncmp(mode_text, "ssd-ro", 6) ||
					 !strncmp(mode_text, "ssd-rw", 6))) {
			mode = mode_text[4] == 'r' && mode_text[5] == 'w'
				       ? LISTENER_SSD_RW
				       : LISTENER_SSD_RO;
			if (mode_text[6] == ':')
				ssd_path = mode_text + 7;
			if (!ssd_path || !*ssd_path) {
				klogf("脚本第 %u 行：%s 需要设备路径", lineno,
				      mode == LISTENER_SSD_RW ? "ssd-rw" : "ssd-ro");
				return;
			}
		} else if (mode_text && strcmp(mode_text, "observe")) {
			klogf("脚本第 %u 行：未知模式 %s", lineno, mode_text);
			return;
		}

		if (dry_run) {
			klogf("listener %u: dry-run，不注册（缓冲区 %u 字节，模式 %s）",
			      id, sb_size, mode == LISTENER_SSD_RW ? "ssd-rw" :
			      mode == LISTENER_SSD_RO ? "ssd-ro" :
			      mode == LISTENER_TIME ? "time" : "observe");
			return;
		}
		register_listener(ctx, id, sb_size, mode, ssd_path);
		return;
	}

	if (!strcmp(verb, "probe") || !strcmp(verb, "raw")) {
		bool raw = verb[0] == 'r';
		const char *name = strtok_r(NULL, " \t", &save);
		const char *rest = save;

		if (!name || !rest) {
			klogf("脚本第 %u 行：%s 缺名字或参数", lineno, verb);
			return;
		}
		if (!ctx->app_id) {
			klogf("%s %s：还没有 app id", verb, name);
			return;
		}
		if (raw)
			run_raw(ctx, name, rest);
		else
			run_probe(ctx, name, rest);
		return;
	}

	if (!strcmp(verb, "sweep")) {
		const char *rest = save;

		if (!rest || !*rest) {
			klogf("脚本第 %u 行：sweep 缺版本表与补丁表", lineno);
			return;
		}
		if (!ctx->app_id) {
			klogf("脚本第 %u 行：sweep 还没有 app id", lineno);
			return;
		}
		if (dry_run) {
			klogf("sweep: dry-run，不发送（%s）", rest);
			return;
		}
		run_sweep(ctx, rest);
		return;
	}

	if (!strcmp(verb, "tzlog")) {
		run_tz_dump(ctx, "tzlog", false);
		return;
	}

	if (!strcmp(verb, "prngclk")) {
		arg = strtok_r(NULL, " \t", &save);
		if (!arg) {
			klogf("脚本第 %u 行：prngclk 缺操作", lineno);
			return;
		}
		run_prng_clk(ctx, arg, lineno);
		return;
	}

	/*
	 * 只看时钟框架：prngclk 会先 of_clk_get 取句柄，而 clk_user 会以
	 * dev_id 出现在 clk_summary 的 consumer 列。脚本开头先跑一次 clk，
	 * 才能分清那行是探针自己取的句柄，还是别处真有人持有这颗时钟。
	 */
	if (!strcmp(verb, "clk")) {
		if (dry_run)
			klogf("clk：dry-run，不读 clk_summary");
		else
			dump_clk_summary("clk");
		return;
	}

	if (!strcmp(verb, "mmio")) {
		run_mmio(save, lineno);
		return;
	}

	if (!strcmp(verb, "ls")) {
		const char *dir = strtok_r(NULL, " \t", &save);
		const char *filter = strtok_r(NULL, " \t", &save);

		if (!dir) {
			klogf("脚本第 %u 行：ls 缺目录", lineno);
			return;
		}
		run_ls(dir, filter, lineno);
		return;
	}

	if (!strcmp(verb, "cat")) {
		const char *path = strtok_r(NULL, " \t", &save);

		if (!path) {
			klogf("脚本第 %u 行：cat 缺路径", lineno);
			return;
		}
		run_cat(path, lineno);
		return;
	}

	if (!strcmp(verb, "link")) {
		const char *path = strtok_r(NULL, " \t", &save);

		if (!path) {
			klogf("脚本第 %u 行：link 缺路径", lineno);
			return;
		}
		run_link(path, lineno);
		return;
	}

	if (!strcmp(verb, "tzdiag")) {
		run_tz_dump(ctx, "tzdiag", true);
		return;
	}

	if (!strcmp(verb, "wait")) {
		unsigned int secs;

		arg = strtok_r(NULL, " \t", &save);
		if (!arg) {
			klogf("脚本第 %u 行：wait 缺秒数", lineno);
			return;
		}
		secs = strtoul(arg, NULL, 0);
		if (dry_run) {
			klogf("wait %u：dry-run，不等待", secs);
			return;
		}
		klogf("wait %u：开始等待", secs);
		sleep(secs);
		klogf("wait %u：结束", secs);
		return;
	}

	if (!strcmp(verb, "action")) {
		arg = strtok_r(NULL, " \t", &save);
		if (arg)
			*action = arg;
		return;
	}

	klogf("脚本第 %u 行：未知指令 %s", lineno, verb);
}

/*
 * 按行执行脚本，反斜杠结尾的行与下一行拼接。返回最后要求的动作。
 * 用 getline 而不是自己切缓冲区：脚本很短，行长度上限也就几百字节。
 */
static const char *run_script(struct probe_ctx *ctx, const char *path)
{
	const char *action = "halt";
	char acc[1024];
	size_t acc_len = 0;
	char *line = NULL;
	size_t cap = 0;
	uint32_t lineno = 0;
	FILE *fp;

	fp = fopen(path, "r");
	if (!fp) {
		klogf("脚本 %s 打不开：%s", path, strerror(errno));
		return action;
	}

	while (getline(&line, &cap, fp) > 0) {
		char *hash;
		size_t len;

		lineno++;
		hash = strchr(line, '#');
		if (hash)
			*hash = '\0';
		trim_line(line);

		len = strlen(line);
		if (acc_len + len + 2 > sizeof(acc)) {
			klogf("脚本第 %u 行：拼接后过长，丢弃", lineno);
			acc_len = 0;
			continue;
		}
		memcpy(acc + acc_len, line, len);
		acc_len += len;

		if (acc_len && acc[acc_len - 1] == '\\') {
			acc[--acc_len] = '\0';
			acc[acc_len++] = ' ';
			continue;
		}

		acc[acc_len] = '\0';
		run_line(ctx, acc, lineno, &action);
		acc_len = 0;
	}

	if (acc_len) {
		acc[acc_len] = '\0';
		run_line(ctx, acc, lineno, &action);
	}

	free(line);
	fclose(fp);
	return action;
}

static void parse_args(int argc, char **argv, const char **script)
{
	int i;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--script") && i + 1 < argc)
			*script = argv[++i];
		else if (!strcmp(argv[i], "--dry-run"))
			dry_run = true;
		else
			klogf("忽略未知参数 %s", argv[i]);
	}
}

/*
 * 模块装载放在后台线程：多数模块的 init 会等固件（msm、ath11k、音频链），
 * 全部装完可能要几分钟，而 qseecom 通道不依赖它们。块设备出来之后 rawdump_log
 * 就能接上，之前的 qtee: 记录也还在 2 MiB 的 log buffer 里。
 */
static void *modprobe_thread(void *arg)
{
	struct modprobe_stat mods;

	(void)arg;
	mods = modprobe_load("/lib/modules", klogf);
	klogf("模块：请求 %u，装载 %u，已在位 %u，失败 %u，装载线程结束",
	      mods.requested, mods.loaded, mods.present, mods.failed);
	return NULL;
}

int main(int argc, char **argv)
{
	const char *script = DEFAULT_SCRIPT;
	const char *action = "halt";
	struct probe_ctx *ctx;
	int ret;

	if (getpid() == 1) {
		pthread_t loader;

		ret = devnode_setup();
		kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
		if (ret)
			klogf("首阶段准备失败：%s", strerror(-ret));
		klogf("首阶段：kmsg 就绪，模块转后台装载");

		/*
		 * UFS 与 QMP PHY 都是模块，块设备出现之前 rawdump_log 没有可写的
		 * 分区。这里补上 init 的 LoadKernelModules() 那一步，但不阻塞探针。
		 */
		if (pthread_create(&loader, NULL, modprobe_thread, NULL))
			klogf("模块线程创建失败：%s", strerror(errno));
		else
			pthread_detach(loader);
	} else {
		kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	}

	parse_args(argc, argv, &script);
	klogf("启动：qtee-smoke %s %s，pid %d，脚本 %s", __DATE__, __TIME__,
	      getpid(), script);

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		klogf("上下文分配失败");
		return 1;
	}
	ctx->q.fd = -1;

	if (dry_run) {
		klogf("dry-run 模式，只解析脚本");
		action = run_script(ctx, script);
		/* 主机上验证脚本用，不需要像 PID 1 那样挂住 */
		klogf("dry-run 结束，动作 %s", action);
		return 0;
	} else {
		/* /dev/qseecom 是 misc 设备，节点同样自己造。通道打不开时脚本照跑：
		 * 图形栈这类诊断只用 ls/cat，与 TEE 无关。 */
		devnode_ensure(DEV_QSEECOM);
		ret = qseecom_open(&ctx->q, DEV_QSEECOM);
		if (ret)
			klogf("打开 %s 失败：%s", DEV_QSEECOM, strerror(-ret));
		else
			klogf("%s 已打开", DEV_QSEECOM);
		action = run_script(ctx, script);
		qseecom_close(&ctx->q);
	}

	klogf("探测结束，动作 %s", action);
	if (!strcmp(action, "poweroff")) {
		sync();
		if (reboot(RB_POWER_OFF))
			klogf("poweroff 失败：%s", strerror(errno));
	} else if (!strcmp(action, "reboot")) {
		/* 经 PSCI 复位回引导链，省掉一次人工断电；复位后 misc 指向 U-Boot */
		sync();
		if (reboot(RB_AUTOBOOT))
			klogf("reboot 失败：%s", strerror(errno));
	} else if (!strcmp(action, "exec-init")) {
		/* Android 的 first stage init 要求这三个挂载点由它自己挂，
		 * 探针提前挂好的那份必须先抽掉，否则 sysfs 的 mount 返回 EBUSY，
		 * InitFatalReboot 直接 abort。 */
		umount2("/sys/kernel/debug", MNT_DETACH);
		umount2("/sys", MNT_DETACH);
		umount2("/proc", MNT_DETACH);
		umount2("/dev", MNT_DETACH);
		execl("/init", "init", NULL);
		klogf("执行 /init 失败：%s", strerror(errno));
	}

	for (;;)
		pause();
	return 0;
}
