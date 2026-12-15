// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * airoha-probe：判定板载 Airoha AG3335 是否需要主机下发固件。
 *
 * 芯片自带的 flash 若能自行启动，通电后会在某个波特率上直接输出 NMEA；若不能，
 * 它只发引导阶段的二进制帧，或者一直静默，等待主机推送固件。两种情况下用户态
 * 与内核的落点完全不同，先用本工具在设备上探测一次：
 *
 *   1. 打开 /dev/airoha_gps，用 0xc0ad 通电；
 *   2. 按给定波特率逐个打开串口，读若干秒原始字节并打印十六进制；
 *   3. 识别出 NMEA（$GNGGA、$GNRMC 一类语句）时，再发一条 $PAIR021*39，
 *      等 $PAIR021,AG3335 的应答。
 *
 * 判据：收到 NMEA 说明芯片自启动，按自启动路线
 * 只补齐电源驱动与串口；只收到二进制帧或长时间静默说明需要主机下发固件，另一条
 * 路线要复用原厂的 anld 守护与固件。
 *
 * 构建（静态链接，adb 推送到设备上运行，需要 root）：
 *   aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static airoha-probe.c -o airoha-probe
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* 与内核驱动、原厂 anld 相同的命令字；数值按协议原样传递，与 _IOC 编码无关 */
#define AIROHA_GPS_POWER_CTRL 0xc0ad
#define AIROHA_GPS_HOST_WAKEUP_CTRL 0xc0ae
#define AIROHA_GPS_GET_DCXO_TYPE 0xc0af

/* 文本镜像与语句类型表的容量，足以容纳几秒的 NMEA 与二进制帧 */
#define TEXT_LIMIT 8192
#define SENTENCE_MAX 8

struct options {
	const char *power_dev;
	const char *tty;
	const char *bauds;
	int seconds;
	int settle;
	int wake;
	bool power;
	bool keep_power;
	bool rtscts;
};

/* 一轮读取的累计结果：文本镜像、字节总数与识别出的语句 */
struct capture {
	char text[TEXT_LIMIT + 1];
	size_t text_len;
	unsigned long bytes;
	char sentences[SENTENCE_MAX][8];
	int sentence_count;
	bool pair_answer;
};

static void usage(const char *prog)
{
	fprintf(stderr,
		"用法:\n"
		"  %s [选项]\n"
		"\n"
		"选项:\n"
		"  --power-dev <路径>  电源控制节点，缺省 /dev/airoha_gps\n"
		"  --tty <路径>        串口节点，缺省 /dev/ttyHS1\n"
		"  --baud <列表>       依次尝试的波特率，逗号分隔，缺省 115200,230400,9600\n"
		"  --seconds <秒>      每个波特率读取的时长，缺省 3\n"
		"  --settle <秒>       通电之后等待芯片启动的时间，缺省 1\n"
		"  --wake <0|1>       通电之后拨动主机唤醒线，缺省不动\n"
		"  --no-power          不碰电源节点，芯片已由别处供电时使用\n"
		"  --keep-power        结束时不断电，连续多轮探针用\n"
		"  --rtscts            打开硬件流控\n",
		prog);
}

static int parse_int(const char *text, const char *label, int min, int max)
{
	char *end;
	long value;

	errno = 0;
	value = strtol(text, &end, 0);
	if (errno || *end != '\0' || value < min || value > max) {
		fprintf(stderr, "%s 不是合法数值: %s\n", label, text);
		exit(2);
	}

	return (int)value;
}

static void parse_args(int argc, char **argv, struct options *opts)
{
	*opts = (struct options){
		.power_dev = "/dev/airoha_gps",
		.tty = "/dev/ttyHS1",
		.bauds = "115200,230400,9600",
		.seconds = 3,
		.settle = 1,
		.wake = -1,
		.power = true,
	};

	for (int i = 1; i < argc; i++) {
		const char *arg = argv[i];

		if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
			usage(argv[0]);
			exit(0);
		} else if (!strcmp(arg, "--power-dev") && i + 1 < argc) {
			opts->power_dev = argv[++i];
		} else if (!strcmp(arg, "--tty") && i + 1 < argc) {
			opts->tty = argv[++i];
		} else if (!strcmp(arg, "--baud") && i + 1 < argc) {
			opts->bauds = argv[++i];
		} else if (!strcmp(arg, "--seconds") && i + 1 < argc) {
			opts->seconds = parse_int(argv[++i], "--seconds", 1, 60);
		} else if (!strcmp(arg, "--settle") && i + 1 < argc) {
			opts->settle = parse_int(argv[++i], "--settle", 0, 60);
		} else if (!strcmp(arg, "--wake") && i + 1 < argc) {
			opts->wake = parse_int(argv[++i], "--wake", 0, 1);
		} else if (!strcmp(arg, "--no-power")) {
			opts->power = false;
		} else if (!strcmp(arg, "--keep-power")) {
			opts->keep_power = true;
		} else if (!strcmp(arg, "--rtscts")) {
			opts->rtscts = true;
		} else {
			fprintf(stderr, "无法识别的选项: %s\n", arg);
			usage(argv[0]);
			exit(2);
		}
	}
}

/*
 * geni 串口的波特率由时钟分频得到，可用的取值是基频的整数分频。这张表覆盖常见的
 * 几档，芯片出厂默认与 anld 的配置都落在 115200 一档。
 */
static speed_t baud_to_speed(int baud)
{
	switch (baud) {
	case 9600:
		return B9600;
	case 19200:
		return B19200;
	case 38400:
		return B38400;
	case 57600:
		return B57600;
	case 115200:
		return B115200;
	case 230400:
		return B230400;
	case 460800:
		return B460800;
	case 921600:
		return B921600;
	default:
		return 0;
	}
}

static int configure_tty(int fd, speed_t speed, bool rtscts)
{
	struct termios tio;

	if (tcgetattr(fd, &tio) < 0)
		return -1;

	/* 原始模式：关闭回显、行缓冲与字符转换，NMEA 与二进制帧都按原样读回 */
	cfmakeraw(&tio);
	tio.c_cflag |= CLOCAL | CREAD;
	if (rtscts)
		tio.c_cflag |= CRTSCTS;
	else
		tio.c_cflag &= ~CRTSCTS;
	tio.c_cc[VMIN] = 0;
	tio.c_cc[VTIME] = 1;

	if (cfsetispeed(&tio, speed) < 0 || cfsetospeed(&tio, speed) < 0)
		return -1;
	if (tcsetattr(fd, TCSANOW, &tio) < 0)
		return -1;

	tcflush(fd, TCIOFLUSH);

	return 0;
}

static double monotonic_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);

	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void hex_dump(unsigned long offset, const unsigned char *data, size_t len)
{
	char ascii[17];
	size_t i;

	while (len > 0) {
		size_t line = len > 16 ? 16 : len;

		printf("  %08lx  ", offset);
		for (i = 0; i < line; i++) {
			printf("%02x ", data[i]);
			ascii[i] = data[i] >= 0x20 && data[i] < 0x7f ? (char)data[i] : '.';
		}
		for (; i < 16; i++)
			printf("   ");
		ascii[line] = '\0';
		printf(" |%s|\n", ascii);

		offset += line;
		data += line;
		len -= line;
	}
	fflush(stdout);
}

/*
 * 文本镜像供语句识别使用：非可打印字节换成 '.'，回车与换行换成空格，二进制帧
 * 因此拼不出伪语句，NMEA 与 $PAIR 应答则原样留在缓冲里。
 */
static void capture_bytes(struct capture *cap, const unsigned char *data, size_t len)
{
	size_t room;

	cap->bytes += len;

	room = TEXT_LIMIT - cap->text_len;
	if (room > len)
		room = len;
	for (size_t i = 0; i < room; i++) {
		unsigned char c = data[i];

		if (c == '\r' || c == '\n')
			cap->text[cap->text_len++] = ' ';
		else if (c >= 0x20 && c < 0x7f)
			cap->text[cap->text_len++] = (char)c;
		else
			cap->text[cap->text_len++] = '.';
	}
	cap->text[cap->text_len] = '\0';
}

/* 从 "$GNGGA," 里提取出 "GNGGA"；语句类型按出现顺序去重 */
static void note_sentences(struct capture *cap)
{
	const char *cursor = cap->text;

	while ((cursor = strchr(cursor, '$')) != NULL) {
		char tag[8];
		size_t tag_len = 0;
		bool known = false;

		cursor++;
		while (tag_len < sizeof(tag) - 1 && cursor[tag_len] >= 'A' && cursor[tag_len] <= 'Z')
			tag_len++;

		/* NMEA 的语句头是五个字符：两个通话方标识加三字母语句名 */
		if (tag_len < 5) {
			cursor += tag_len;
			continue;
		}

		memcpy(tag, cursor, 5);
		tag[5] = '\0';
		cursor += 5;

		if (!strcmp(tag, "PAIR0") && !strncmp(cursor, "21", 2))
			cap->pair_answer = true;

		for (int i = 0; i < cap->sentence_count; i++)
			known |= !strcmp(cap->sentences[i], tag);
		if (!known && cap->sentence_count < SENTENCE_MAX)
			strcpy(cap->sentences[cap->sentence_count++], tag);
	}
}

/* 读到截止时间为止，把每个字节按十六进制打印出来，同时累计语句识别用的文本 */
static void capture_until(int fd, double until, struct capture *cap)
{
	unsigned char buf[4096];

	while (true) {
		double left = until - monotonic_now();
		struct pollfd pfd = {.fd = fd, .events = POLLIN};
		ssize_t got;
		int ready;

		if (left <= 0)
			break;

		ready = poll(&pfd, 1, (int)(left * 1000) + 1);
		if (ready < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "poll 失败: %s\n", strerror(errno));
			break;
		}
		if (!ready)
			break;

		got = read(fd, buf, sizeof(buf));
		if (got < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			fprintf(stderr, "读取串口失败: %s\n", strerror(errno));
			break;
		}
		if (got == 0)
			continue;

		hex_dump(cap->bytes, buf, (size_t)got);
		capture_bytes(cap, buf, (size_t)got);
	}
}

int main(int argc, char **argv)
{
	struct options opts;
	char *bauds;
	int power_fd = -1;
	int answer_fd = -1;
	char answer_baud[16] = "";
	bool nmea_seen = false;
	bool bytes_seen = false;
	int ret = 1;

	parse_args(argc, argv, &opts);

	if (opts.power) {
		long dcxo;

		power_fd = open(opts.power_dev, O_RDWR);
		if (power_fd < 0) {
			fprintf(stderr, "打开 %s 失败: %s\n", opts.power_dev, strerror(errno));
			return 2;
		}

		dcxo = ioctl(power_fd, AIROHA_GPS_GET_DCXO_TYPE, 0);
		if (dcxo < 0)
			printf("DCXO 类型: 读取失败 (%s)\n", strerror(errno));
		else
			printf("DCXO 类型: %ld（%s）\n", dcxo, dcxo ? "使用 DCXO" : "不使用 DCXO");

		if (ioctl(power_fd, AIROHA_GPS_POWER_CTRL, 1) < 0) {
			fprintf(stderr, "通电失败: %s\n", strerror(errno));
			close(power_fd);
			return 2;
		}

		/* 通电之后驱动已把唤醒线拉到高电平；显式给 --wake 时再改一次，用来对照时序 */
		if (opts.wake >= 0 && ioctl(power_fd, AIROHA_GPS_HOST_WAKEUP_CTRL, opts.wake) < 0) {
			fprintf(stderr, "设置唤醒线失败: %s\n", strerror(errno));
			close(power_fd);
			return 2;
		}
		printf("已通电，等待 %d 秒\n", opts.settle);
		sleep((unsigned int)opts.settle);
	} else {
		printf("跳过电源控制\n");
	}

	bauds = strdup(opts.bauds);
	if (!bauds) {
		fprintf(stderr, "内存不足\n");
		ret = 2;
		goto out;
	}

	for (char *item = strtok(bauds, ","); item; item = strtok(NULL, ",")) {
		struct capture cap = {0};
		int baud = parse_int(item, "波特率", 300, 4000000);
		speed_t speed = baud_to_speed(baud);
		int fd;

		if (!speed) {
			fprintf(stderr, "%d 不在支持的波特率表里，跳过\n", baud);
			continue;
		}

		fd = open(opts.tty, O_RDWR | O_NOCTTY | O_NONBLOCK);
		if (fd < 0) {
			fprintf(stderr, "打开 %s 失败: %s\n", opts.tty, strerror(errno));
			ret = 2;
			free(bauds);
			goto out;
		}
		if (configure_tty(fd, speed, opts.rtscts) < 0) {
			fprintf(stderr, "%d: 配置串口失败: %s，跳过\n", baud, strerror(errno));
			close(fd);
			continue;
		}

		printf("\n== %d %s，读取 %d 秒 ==\n", baud, opts.rtscts ? "8N1 硬件流控" : "8N1",
		       opts.seconds);
		capture_until(fd, monotonic_now() + opts.seconds, &cap);
		note_sentences(&cap);

		printf("  收到 %lu 字节\n", cap.bytes);
		if (cap.sentence_count) {
			printf("  NMEA 语句:");
			for (int i = 0; i < cap.sentence_count; i++)
				printf(" %s", cap.sentences[i]);
			printf("\n");
			if (cap.pair_answer)
				printf("  $PAIR021 应答已出现\n");
			nmea_seen = true;
		}
		if (cap.bytes)
			bytes_seen = true;

		/* 识别出自启动之后，这一档留给后面的 $PAIR 查询，其余关闭 */
		if (nmea_seen && answer_fd < 0) {
			answer_fd = fd;
			snprintf(answer_baud, sizeof(answer_baud), "%d", baud);
		} else {
			close(fd);
		}
		if (nmea_seen)
			break;
	}

	free(bauds);

	if (nmea_seen) {
		/*
		 * 芯片自启动，接着探测 $PAIR 的版本应答：这条命令只有主固件运行时才回答，
		 * 除 NMEA 之外再补一条「芯片自带 flash」的正面证据。
		 */
		if (answer_fd >= 0) {
			static const char pair_query[] = "$PAIR021*39\r\n";
			struct capture cap = {0};

			printf("\n== 在 %s 上查询 $PAIR021 ==\n", answer_baud);
			if (write(answer_fd, pair_query, sizeof(pair_query) - 1) < 0)
				fprintf(stderr, "写 $PAIR021 失败: %s\n", strerror(errno));
			capture_until(answer_fd, monotonic_now() + 3, &cap);
			note_sentences(&cap);
			if (cap.pair_answer)
				printf("$PAIR021 有应答，芯片运行着主固件\n");
			else
				printf("$PAIR021 没有应答\n");
			close(answer_fd);
		}
		printf("\n判定：芯片自启动输出 NMEA，采用自启动路线（路线一）。\n");
		ret = 0;
	} else if (bytes_seen) {
		printf("\n判定：只收到二进制帧，没有 NMEA。芯片需要主机下发固件（路线二）。\n");
	} else {
		printf("\n判定：串口全程静默。芯片可能未上电，也可能需要主机下发固件（路线二）。\n");
	}

out:
	if (power_fd >= 0) {
		if (!opts.keep_power) {
			if (ioctl(power_fd, AIROHA_GPS_POWER_CTRL, 0) < 0)
				fprintf(stderr, "断电失败: %s\n", strerror(errno));
			else
				printf("已断电\n");
		}
		close(power_fd);
	}

	return ret;
}
