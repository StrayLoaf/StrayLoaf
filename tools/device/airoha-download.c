// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * airoha-download：把 AG3335 的引导程序、固件与配置经 SE0 串口下发给芯片。
 *
 * 芯片的 flash 里只有 bootloader，没有可启动的固件时，通电后串口只出现引导日志，
 * 末行 System halt!，等待主机接管。下发通道的时序按 Quectel 的 AG3335 升级文档：
 * 握手、关看门狗、送 DA（slave_da_UART.bin）、跳转 DA、与 DA 同步、按 4 KiB 分块写
 * 三段镜像，最后断开让芯片复位。所有多字节字段按大端发送，逐条命令都校验芯片回显。
 *
 * 芯片侧文件与烧写地址（原厂 vendor 分区 /vendor/bin/airoha/ 下）：
 *   ag3335_bootloader.bin  0x08003000
 *   gnss_demo.bin          0x08013000
 *   gnss_config.bin        0x083ff000
 * 分区表 0x08000000 保持原样：只有 --format 才整片擦除，之后需要另写 partition_table.bin。
 *
 * 构建（静态链接，adb 推送到设备上以 root 运行）：
 *   aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static airoha-download.c -o airoha-download
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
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

/* 芯片侧地址，取自 DA 的 flash 报告与升级文档 */
#define DA_ADDRESS 0x04204000u
#define BOOTLOADER_ADDRESS 0x08003000u
#define FIRMWARE_ADDRESS 0x08013000u
#define CONFIG_ADDRESS 0x083ff000u
#define FORMAT_BEGIN 0x08000000u
#define FORMAT_LENGTH 0x00400000u

/* 每包 4 KiB：DA 的写 flash 命令只接受这个粒度 */
#define PACKET_SIZE 4096

static int tty_fd = -1;
static int power_fd = -1;
static bool verbose;
static speed_t download_baud = B921600;

static void die(const char *what)
{
	fprintf(stderr, "%s: %s\n", what, errno ? strerror(errno) : "失败");
	exit(1);
}

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void dump(const char *tag, const unsigned char *data, size_t len)
{
	if (!verbose)
		return;
	printf("  %s:", tag);
	for (size_t i = 0; i < len; i++)
		printf(" %02x", data[i]);
	printf("\n");
	fflush(stdout);
}

static void write_all(const void *buf, size_t len)
{
	const unsigned char *p = buf;
	size_t done = 0;

	while (done < len) {
		ssize_t r = write(tty_fd, p + done, len - done);

		if (r < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			die("写串口");
		}
		done += (size_t)r;
	}
	dump("tx", buf, len > 64 ? 64 : len);
}

/* 读满 len 个字节，超时返回 false */
static bool read_exact(void *buf, size_t len, int timeout_ms)
{
	unsigned char *p = buf;
	size_t done = 0;
	double until = now() + timeout_ms / 1000.0;

	while (done < len) {
		struct pollfd pfd = {.fd = tty_fd, .events = POLLIN};
		double left = until - now();
		int ready;
		ssize_t r;

		if (left <= 0)
			return false;
		ready = poll(&pfd, 1, (int)(left * 1000) + 1);
		if (ready < 0) {
			if (errno == EINTR)
				continue;
			die("poll");
		}
		if (!ready)
			continue;
		r = read(tty_fd, p + done, len - done);
		if (r < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			die("读串口");
		}
		done += (size_t)r;
	}
	dump("rx", buf, len > 64 ? 64 : len);
	return true;
}

static bool expect(const void *want, size_t len, int timeout_ms, const char *what)
{
	unsigned char got[64];

	if (!read_exact(got, len, timeout_ms)) {
		fprintf(stderr, "%s: 没有收到应答\n", what);
		return false;
	}
	if (memcmp(got, want, len)) {
		fprintf(stderr, "%s: 应答不符，期望", what);
		for (size_t i = 0; i < len; i++)
			printf(" %02x", ((const unsigned char *)want)[i]);
		printf("，收到");
		for (size_t i = 0; i < len; i++)
			printf(" %02x", got[i]);
		printf("\n");
		return false;
	}
	return true;
}

static void put_be32(unsigned char *p, uint32_t v)
{
	p[0] = v >> 24;
	p[1] = v >> 16;
	p[2] = v >> 8;
	p[3] = v;
}

static void put_be16(unsigned char *p, unsigned v)
{
	p[0] = v >> 8;
	p[1] = v;
}

static uint32_t get_be32(const unsigned char *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static unsigned get_be16(const unsigned char *p)
{
	return (unsigned)p[0] << 8 | p[1];
}

static void send_u8(unsigned char b)
{
	write_all(&b, 1);
}

static void send_be32(uint32_t v)
{
	unsigned char b[4];

	put_be32(b, v);
	write_all(b, 4);
}

/* 命令字节与 4 字节字段都要回显，不一致即终止 */
static void echo_u8(unsigned char b, const char *what)
{
	unsigned char want = b;

	send_u8(b);
	if (!expect(&want, 1, 2000, what))
		exit(1);
}

static void echo_be32(uint32_t v, const char *what)
{
	unsigned char want[4];

	put_be32(want, v);
	send_be32(v);
	if (!expect(want, 4, 2000, what))
		exit(1);
}

static void echo_be16(unsigned v, const char *what)
{
	unsigned char buf[2];

	put_be16(buf, v);
	write_all(buf, 2);
	if (!expect(buf, 2, 2000, what))
		exit(1);
}

static void check_status(const char *what)
{
	unsigned char s[2];

	if (!read_exact(s, 2, 2000)) {
		fprintf(stderr, "%s: 没有收到 BROM 状态\n", what);
		exit(1);
	}
	if (get_be16(s) == 0x1000) {
		fprintf(stderr, "%s: BROM 报错 0x1000\n", what);
		exit(1);
	}
}

static void set_baud(speed_t baud)
{
	struct termios tio;

	if (tcgetattr(tty_fd, &tio))
		die("tcgetattr");
	cfmakeraw(&tio);
	tio.c_cflag |= CLOCAL | CREAD;
	tio.c_cflag &= ~CRTSCTS;
	cfsetispeed(&tio, baud);
	cfsetospeed(&tio, baud);
	tio.c_cc[VMIN] = 0;
	tio.c_cc[VTIME] = 0;
	if (tcsetattr(tty_fd, TCSANOW, &tio))
		die("tcsetattr");
}

static void open_tty(const char *path, int baud)
{
	struct termios tio;

	tty_fd = open(path, O_RDWR | O_NOCTTY);
	if (tty_fd < 0)
		die(path);
	if (tcgetattr(tty_fd, &tio))
		die("tcgetattr");
	cfmakeraw(&tio);
	tio.c_cflag |= CLOCAL | CREAD;
	tio.c_cflag &= ~CRTSCTS;
	cfsetispeed(&tio, baud);
	cfsetospeed(&tio, baud);
	tio.c_cc[VMIN] = 0;
	tio.c_cc[VTIME] = 0;
	if (tcsetattr(tty_fd, TCSANOW, &tio))
		die("tcsetattr");
	tcflush(tty_fd, TCIOFLUSH);
}

/*
 * 通电后芯片等待 150 ms 内的 0xA0；错过窗口时它停在 System halt!，仍会应答重复的
 * 0xA0，所以一直发到 0x5F 为止。随后 0A→F5、50→AF、05→FA 确认进入下载模式。
 */
static void handshake(void)
{
	unsigned char want, got = 0;
	bool synced = false;

	printf("== 握手\n");
	for (int i = 0; i < 400 && !synced; i++) {
		send_u8(0xa0);
		if (read_exact(&got, 1, 100) && got == 0x5f)
			synced = true;
	}
	if (!synced) {
		fprintf(stderr, "握手失败：没有收到 0x5f\n");
		exit(1);
	}

	/* 握手的三步是请求/应答，应答字节与请求不同 */
	want = 0xf5;
	send_u8(0x0a);
	if (!expect(&want, 1, 2000, "握手 0x0a"))
		exit(1);
	want = 0xaf;
	send_u8(0x50);
	if (!expect(&want, 1, 2000, "握手 0x50"))
		exit(1);
	want = 0xfa;
	send_u8(0x05);
	if (!expect(&want, 1, 2000, "握手 0x05"))
		exit(1);
}

/* 关看门狗：整片擦除与写镜像耗时较长，保留看门狗会让芯片中途自行复位 */
static void disable_wdt(void)
{
	printf("== 关看门狗\n");
	echo_u8(0xd2, "关看门狗 0xd2");
	echo_be32(0xa2080000, "看门狗寄存器地址");
	echo_be32(0x00000001, "看门狗使能");
	check_status("关看门狗");
	echo_be16(0x0010, "看门狗值");
	check_status("设置看门狗");
}

/* DA 的校验和：按 16 位字异或，尾部奇数字节单独异或 */
static uint16_t da_checksum(const unsigned char *buf, size_t len)
{
	uint16_t sum = 0;

	for (size_t i = 0; i + 1 < len; i += 2)
		sum ^= (uint16_t)(buf[i] | buf[i + 1] << 8);
	if (len & 1)
		sum ^= buf[len - 1];
	return sum;
}

static void send_da(const unsigned char *da, size_t len)
{
	unsigned char want[2], got[2];

	printf("== 送 DA（%zu 字节）\n", len);
	echo_u8(0xd7, "送 DA 0xd7");
	echo_be32(DA_ADDRESS, "DA 地址");
	echo_be32((uint32_t)len, "DA 长度");
	echo_be32(0, "DA 保留字段");
	check_status("送 DA");

	for (size_t sent = 0; sent < len; sent += 1024)
		write_all(da + sent, len - sent < 1024 ? len - sent : 1024);

	put_be16(want, da_checksum(da, len));
	if (!read_exact(got, 2, 5000)) {
		fprintf(stderr, "DA: 没有收到校验和\n");
		exit(1);
	}
	if (get_be16(got) != get_be16(want)) {
		fprintf(stderr, "DA 校验和不符：芯片 %04x，本地 %04x\n", get_be16(got),
			get_be16(want));
		exit(1);
	}
	check_status("DA 校验和");
}

static void jump_da(void)
{
	unsigned char want = 0xc0;

	printf("== 跳转 DA\n");
	echo_u8(0xd5, "跳转 DA 0xd5");
	echo_be32(DA_ADDRESS, "DA 入口");
	check_status("跳转 DA");
	if (!expect(&want, 1, 2000, "DA 启动"))
		exit(1);
}

struct flash_info {
	unsigned manufacturer;
	unsigned device1;
	unsigned device2;
	uint32_t mount;
	uint32_t base;
	uint32_t size;
};

/* 按字节读到空闲，首字节最多等 2 秒，后续字节间隔超过 200 ms 视为结束 */
static size_t read_report(unsigned char *buf, size_t cap)
{
	size_t got = 0;

	while (got < cap && read_exact(buf + got, 1, got ? 200 : 2000))
		got++;
	return got;
}

/*
 * 与 DA 同步并读取 flash 报告。同步序列末字节的 5A 让 DA 准备切到下载波特率，
 * 主机等待 100 ms 后换速，再以 0xC0 探测 DA 的同步应答。
 */

static void sync_da(struct flash_info *info)
{
	unsigned char b[32];
	unsigned char want, got;
	size_t len;
	bool synced = false;

	printf("== 与 DA 同步\n");
	want = 0x0c;
	send_u8(0x3f);
	if (!expect(&want, 1, 2000, "同步 0x3f"))
		exit(1);
	want = 0x3f;
	send_u8(0xf3);
	if (!expect(&want, 1, 2000, "同步 0xf3"))
		exit(1);
	want = 0xf3;
	send_u8(0xc0);
	if (!expect(&want, 1, 2000, "同步 0xc0"))
		exit(1);
	/* 以下字节序列按原厂 anld 的 syncWithDA 状态机 */
	send_u8(0x0c);
	send_u8(0x00);
	want = 0x5a;
	if (!expect(&want, 1, 2000, "同步 0x5a"))
		exit(1);
	want = 0x69;
	if (!expect(&want, 1, 2000, "同步 0x69 第一帧"))
		exit(1);
	send_u8(0x5a);
	send_u8(0x00);
	if (!expect(&want, 1, 2000, "同步 0x5a00"))
		exit(1);
	send_u8(0x5a);
	if (!expect(&want, 1, 2000, "同步 0x5a 第一帧"))
		exit(1);
	send_u8(0x5a);
	/*
	 * 最后这个 5A 让 DA 切换波特率；原厂先等 100 ms 再改主机 tty，
	 * 随后用 0xC0 探测 DA 在新速率上的同步应答。
	 */
	usleep(100000);
	set_baud(download_baud);
	for (int i = 0; i < 20; i++) {
		send_u8(0xc0);
		if (read_exact(&got, 1, 500) && got == 0xc0) {
			synced = true;
			break;
		}
		printf("  等待 DA 换速应答（%d）\n", i + 1);
	}
	if (!synced) {
		fprintf(stderr, "同步换速: DA 没有回 0xC0\n");
		exit(1);
	}
	send_u8(0x5a);
	want = 0x5a;
	if (!expect(&want, 1, 2000, "同步 0x5a 回显"))
		exit(1);
	want = 0x69;
	if (!expect(&want, 1, 2000, "同步 0x69 重同步"))
		exit(1);
	send_u8(0x5a);
	len = read_report(b, sizeof(b));
	if (len < 2 || b[len - 1] != 0x5a) {
		fprintf(stderr, "同步: flash 报告不完整（收到 %zu 字节）\n", len);
		exit(1);
	}
	len--;
	if (len != 18 && len != 10) {
		fprintf(stderr, "同步: flash 报告长度异常（%zu 字节）\n", len);
		exit(1);
	}
	info->manufacturer = get_be16(b);
	info->device1 = get_be16(b + 2);
	info->device2 = get_be16(b + 4);
	info->mount = get_be32(b + 6);
	if (len == 18) {
		info->base = get_be32(b + 10);
		info->size = get_be32(b + 14);
	} else {
		/* DA 读 flash ID 失败时只回三个 ID 与 0xCAC */
		info->base = 0;
		info->size = 0;
		fprintf(stderr, "警告: DA 未识别 flash，报告只有 10 字节\n");
	}
	printf("   flash: 厂商 %04x，设备 %04x/%04x，挂载 %08x，基址 %08x，容量 %08x\n",
	       info->manufacturer, info->device1, info->device2, info->mount, info->base,
	       info->size);
	send_u8(0x5a);
}

/* 整片擦除：DA 逐段回 00000BCD 加一个进度字节，主机每收到一段回 0x5A */
static void format_flash(uint32_t begin, uint32_t length)
{
	unsigned char want = 0x5a, done = 0xff, head[4];
	int rounds = 0;

	printf("== 擦除 flash（%08x，%u 字节）\n", begin, length);
	send_u8(0xd4);
	send_u8(0x00);
	send_be32(begin);
	send_be32(length);
	if (!expect((unsigned char *)"\x5a\x5a", 2, 5000, "擦除开始"))
		exit(1);
	for (;;) {
		if (!read_exact(head, 4, 60000)) {
			fprintf(stderr, "擦除: 没有收到进度\n");
			exit(1);
		}
		if (get_be32(head) != 0x00000bcd) {
			fprintf(stderr, "擦除: 进度头异常 %08x\n", get_be32(head));
			exit(1);
		}
		if (!read_exact(&done, 1, 60000)) {
			fprintf(stderr, "擦除: 没有收到进度值\n");
			exit(1);
		}
		printf("   进度 %u%%\n", done);
		send_u8(0x5a);
		if (done >= 100)
			break;
		if (++rounds > 200) {
			fprintf(stderr, "擦除: 进度不推进\n");
			exit(1);
		}
	}
	if (!expect(&want, 1, 5000, "擦除结束"))
		exit(1);
}

static uint32_t packet_sum(const unsigned char *buf, size_t len)
{
	uint32_t sum = 0;

	for (size_t i = 0; i < len; i++)
		sum += buf[i];
	return sum;
}

/*
 * 写一段镜像：B2 + 地址 + 4 KiB 对齐的总长 + 包长，逐包 4 KiB 加 4 字节校验和。
 * 末包不足 4 KiB 时补零、最后一字节补 0xFF，与原厂工具一致。
 */
static void send_image(uint32_t address, const unsigned char *data, size_t len,
		       bool bootloader)
{
	size_t total = (len + PACKET_SIZE - 1) / PACKET_SIZE * PACKET_SIZE;
	unsigned char *image = calloc(1, total);
	unsigned char *packet = malloc(PACKET_SIZE);
	unsigned char want;
	uint32_t whole = 0;

	if (!image || !packet)
		die("malloc");
	memcpy(image, data, len);
	image[total - 1] = 0xff;

	printf("== 写镜像 %08x（%zu 字节，%zu 字节对齐）\n", address, len, total);
	send_u8(0xb2);
	send_be32(address);
	send_be32((uint32_t)total);
	send_be32(PACKET_SIZE);
	if (!expect((unsigned char *)"\x5a\x5a", 2, 5000, "写镜像开始"))
		exit(1);

	for (size_t off = 0; off < total; off += PACKET_SIZE) {
		unsigned char sum[4];
		uint32_t local;

		memcpy(packet, image + off, PACKET_SIZE);
		local = packet_sum(packet, PACKET_SIZE);
		whole += local;
		write_all(packet, PACKET_SIZE);
		put_be32(sum, local);
		write_all(sum, 4);
		want = 0x69;
		if (!expect(&want, 1, 10000, "镜像包应答"))
			exit(1);
		if (verbose)
			printf("   %zu/%zu\n", off + PACKET_SIZE, total);
	}

	want = 0x5a;
	if (!expect(&want, 1, 10000, "镜像收尾"))
		exit(1);
	put_be32(packet, whole);
	write_all(packet, 4);
	if (!expect(&want, 1, 10000, "整镜像校验和"))
		exit(1);
	send_u8(bootloader ? 0x5a : 0xa5);
	if (!expect(&want, 1, 10000, "镜像类型确认"))
		exit(1);

	free(packet);
	free(image);
}

/* 断开：写看门狗秒数后 DA 让芯片复位，复位后从新写的镜像启动 */
static void disconnect(unsigned seconds)
{
	unsigned char want = 0x5a;

	printf("== 断开，%u 秒后复位\n", seconds);
	send_u8(0xdb);
	send_u8(seconds >> 8);
	send_u8(seconds);
	if (!expect(&want, 1, 5000, "断开"))
		exit(1);
}

static unsigned char *load_file(const char *dir, const char *name, size_t *len)
{
	char path[512];
	unsigned char *buf;
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	f = fopen(path, "rb");
	if (!f)
		die(path);
	if (fseek(f, 0, SEEK_END) || (*len = (size_t)ftell(f)) == 0)
		die(path);
	rewind(f);
	buf = malloc(*len);
	if (!buf)
		die("malloc");
	if (fread(buf, 1, *len, f) != *len)
		die(path);
	fclose(f);
	printf("读入 %s（%zu 字节）\n", name, *len);
	return buf;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"用法：%s [选项]\n"
		"\n"
		"  --dir <目录>        芯片侧文件所在目录，缺省当前目录\n"
		"  --tty <路径>        串口节点，缺省 /dev/ttyHS1\n"
		"  --power-dev <路径>  电源控制节点，缺省 /dev/airoha_gps\n"
		"  --no-power          不碰电源与唤醒线，芯片已由别处供电时使用\n"
		"  --format            整片擦除后再写镜像\n"
		"  --bootloader-only   只写引导程序，不动固件与配置\n"
		"  --no-write          只走到 DA 报告，不擦除也不写镜像\n"
		"  --download-baud <波特率>  同步之后 DA 使用的速率，缺省 921600\n"
		"  -v                  打印收发字节\n",
		prog);
}

int main(int argc, char **argv)
{
	const char *dir = ".";
	const char *tty = "/dev/ttyHS1";
	const char *power_dev = "/dev/airoha_gps";
	bool power = true, do_format = false, bootloader_only = false, no_write = false;
	size_t da_len, bt_len, fw_len, cfg_len;
	unsigned char *da, *bt, *fw, *cfg;
	struct flash_info info;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			usage(argv[0]);
			return 0;
		} else if (!strcmp(argv[i], "--dir") && i + 1 < argc) {
			dir = argv[++i];
		} else if (!strcmp(argv[i], "--tty") && i + 1 < argc) {
			tty = argv[++i];
		} else if (!strcmp(argv[i], "--power-dev") && i + 1 < argc) {
			power_dev = argv[++i];
		} else if (!strcmp(argv[i], "--no-power")) {
			power = false;
		} else if (!strcmp(argv[i], "--format")) {
			do_format = true;
		} else if (!strcmp(argv[i], "--bootloader-only")) {
			bootloader_only = true;
		} else if (!strcmp(argv[i], "--no-write")) {
			no_write = true;
		} else if (!strcmp(argv[i], "--download-baud") && i + 1 < argc) {
			long rate = strtol(argv[++i], NULL, 10);

			if (rate == 115200)
				download_baud = B115200;
			else if (rate == 921600)
				download_baud = B921600;
			else {
				fprintf(stderr, "下载波特率只支持 115200 与 921600\n");
				return 2;
			}
		} else if (!strcmp(argv[i], "-v")) {
			verbose = true;
		} else {
			usage(argv[0]);
			return 2;
		}
	}

	da = load_file(dir, "slave_da_UART.bin", &da_len);
	bt = load_file(dir, "ag3335_bootloader.bin", &bt_len);
	fw = load_file(dir, "gnss_demo.bin", &fw_len);
	cfg = load_file(dir, "gnss_config.bin", &cfg_len);

	if (power) {
		power_fd = open(power_dev, O_RDWR);
		if (power_fd < 0)
			die(power_dev);
		/* 先断电再上电，保证芯片从复位状态开始等待 0xA0 */
		if (ioctl(power_fd, AIROHA_GPS_POWER_CTRL, 0) < 0)
			die("断电");
		usleep(100000);
		if (ioctl(power_fd, AIROHA_GPS_POWER_CTRL, 1) < 0)
			die("通电");
		if (ioctl(power_fd, AIROHA_GPS_HOST_WAKEUP_CTRL, 1) < 0)
			die("主机唤醒线");
	}

	open_tty(tty, B115200);
	handshake();
	disable_wdt();
	send_da(da, da_len);
	jump_da();
	sync_da(&info);

	if (no_write) {
		printf("停留在 DA 报告，未擦除也未写入\n");
		return 0;
	}
	if (do_format) {
		if (info.base != FORMAT_BEGIN) {
			fprintf(stderr, "flash 基址 %08x 与预期 %08x 不符\n", info.base,
				FORMAT_BEGIN);
			return 1;
		}
		format_flash(info.base, FORMAT_LENGTH);
	}

	send_image(BOOTLOADER_ADDRESS, bt, bt_len, true);
	if (!bootloader_only) {
		send_image(FIRMWARE_ADDRESS, fw, fw_len, false);
		send_image(CONFIG_ADDRESS, cfg, cfg_len, false);
	}
	disconnect(5);

	free(da);
	free(bt);
	free(fw);
	free(cfg);
	if (power_fd >= 0)
		close(power_fd);
	close(tty_fd);
	printf("下发完成\n");
	return 0;
}
