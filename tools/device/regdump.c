// SPDX-License-Identifier: GPL-2.0-only
/*
 * 通过 /dev/mem 读写 32 位 MMIO 寄存器。
 *
 * 用法：
 *   regdump dump <物理地址> <字节数>   按 16 字节一行读取
 *   regdump poke <物理地址> [值]       写入（带值）或读取单个寄存器
 *
 * 仅用于硬件调试。访问目标区域需要内核放开限制，例如在命令行加入
 * iomem=relaxed，或关闭 CONFIG_STRICT_DEVMEM。
 *
 * 构建（静态链接，供 SD 根文件系统使用）：
 *   aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static regdump.c -o regdump
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void usage(const char *prog)
{
	fprintf(stderr, "用法:\n"
		"  %s dump <物理地址> <字节数>\n"
		"  %s poke <物理地址> [值]\n", prog, prog);
}

static unsigned long parse_ul(const char *text, const char *label)
{
	char *end;
	unsigned long value;

	errno = 0;
	value = strtoul(text, &end, 0);
	if (errno || *end != '\0') {
		fprintf(stderr, "%s 不是合法数值: %s\n", label, text);
		exit(1);
	}
	return value;
}

/*
 * 映射覆盖 [phys, phys + length) 的页区域。mmap 的偏移必须是页对齐的，
 * 因此从所在页起始地址映射，并返回页内偏移供调用方使用。
 */
static volatile unsigned char *map_region(unsigned long phys, size_t length,
					  int writable, size_t *inner,
					  size_t *mapped)
{
	long page = sysconf(_SC_PAGESIZE);
	off_t base;
	void *map;
	int fd;
	int prot = writable ? (PROT_READ | PROT_WRITE) : PROT_READ;
	int flags = writable ? (O_RDWR | O_SYNC) : (O_RDONLY | O_SYNC);

	if (page <= 0) {
		fprintf(stderr, "无法取得页大小\n");
		exit(1);
	}

	base = (off_t)(phys & ~(unsigned long)(page - 1));
	*inner = phys - (unsigned long)base;
	*mapped = *inner + length;

	fd = open("/dev/mem", flags);
	if (fd < 0) {
		fprintf(stderr, "打开 /dev/mem: %s\n", strerror(errno));
		exit(1);
	}

	map = mmap(NULL, *mapped, prot, MAP_SHARED, fd, base);
	close(fd);
	if (map == MAP_FAILED) {
		fprintf(stderr, "mmap: %s\n", strerror(errno));
		exit(1);
	}
	return map;
}

static void dump_regs(unsigned long phys, size_t length)
{
	volatile unsigned char *map;
	size_t inner, mapped;
	size_t words, i;

	if (!length) {
		fprintf(stderr, "读取长度不能为空\n");
		exit(1);
	}

	map = map_region(phys, length, 0, &inner, &mapped);
	words = (length + 3) / 4;

	for (i = 0; i < words; i++) {
		volatile uint32_t *reg = (volatile uint32_t *)(map + inner + i * 4);

		if ((i % 4) == 0) {
			if (i)
				printf("\n");
			printf("%08lx:", phys + i * 4);
		}
		printf(" %08x", *reg);
	}
	printf("\n");

	munmap((void *)map, mapped);
}

static void poke_reg(unsigned long phys, int has_value, uint32_t value)
{
	volatile unsigned char *map;
	volatile uint32_t *reg;
	size_t inner, mapped;
	uint32_t before, after;

	map = map_region(phys, 4, has_value, &inner, &mapped);
	reg = (volatile uint32_t *)(map + inner);

	before = *reg;
	if (has_value)
		*reg = value;
	after = *reg;

	if (has_value)
		printf("%08lx: 写入 0x%08x，读回 0x%08x（原值 0x%08x）\n",
		       phys, value, after, before);
	else
		printf("%08lx = 0x%08x\n", phys, after);

	munmap((void *)map, mapped);
}

int main(int argc, char **argv)
{
	unsigned long phys;

	if (argc < 3) {
		usage(argv[0]);
		return 1;
	}

	phys = parse_ul(argv[2], "物理地址");

	if (!strcmp(argv[1], "dump")) {
		if (argc != 4) {
			usage(argv[0]);
			return 1;
		}
		dump_regs(phys, parse_ul(argv[3], "长度"));
		return 0;
	}

	if (!strcmp(argv[1], "poke")) {
		if (argc == 3) {
			poke_reg(phys, 0, 0);
			return 0;
		}
		if (argc == 4) {
			poke_reg(phys, 1, (uint32_t)parse_ul(argv[3], "寄存器值"));
			return 0;
		}
	}

	usage(argv[0]);
	return 1;
}
