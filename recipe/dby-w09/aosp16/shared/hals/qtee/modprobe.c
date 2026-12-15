/* SPDX-License-Identifier: GPL-2.0-only
 *
 * 首阶段模块装载，接口见 include/modprobe.h。
 *
 * 两份索引都在模块平铺之后生成，路径相对模块目录（Android 的模块目录是扁平的，
 * modules.dep 里也就没有子目录前缀）：
 *
 *   modules.load   每行一个文件名，清单来自当前配方的 modules.list
 *   modules.dep    每行「文件名: 依赖1 依赖2」，由 depmod 生成，依赖不保证出现
 *                  在 modules.load 里
 *
 * 因此请求清单之外还要按 modules.dep 补依赖，装载顺序必须依赖在前。DFS 顺便
 * 挡掉环状声明，深度上限只是保险，实际依赖链最多三四层。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "modprobe.h"

#define MAX_MODULES 512
#define MAX_DEPTH 32

enum mod_state {
	MOD_NEW,
	MOD_BUSY, /* 正在处理依赖，用于挡环 */
	MOD_DONE,
};

struct mod_entry {
	char *name; /* 指向索引缓冲区内部，已就地切成单个文件名 */
	char *deps; /* 同上，空格分隔；首次遍历时被 strtok_r 就地切分 */
	enum mod_state state;
};

struct mod_ctx {
	const char *dir;
	modprobe_log log;
	char *dep_buf;
	struct mod_entry entries[MAX_MODULES];
	unsigned int count;
	struct modprobe_stat stat;
};

static char *join_path(const char *dir, const char *name)
{
	size_t len = strlen(dir) + strlen(name) + 2;
	char *path = malloc(len);

	if (path)
		snprintf(path, len, "%s/%s", dir, name);
	return path;
}

/* 返回 NUL 结尾的整份文件内容；失败返回 NULL 并保留 errno。调用者 free。 */
static char *read_file(const char *path)
{
	char *buf = NULL;
	size_t cap = 0, len = 0;
	ssize_t got;
	int fd;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return NULL;

	for (;;) {
		if (len + 1 >= cap) {
			char *grown = realloc(buf, cap ? cap * 2 : 8192);

			if (!grown) {
				free(buf);
				close(fd);
				errno = ENOMEM;
				return NULL;
			}
			cap = cap ? cap * 2 : 8192;
			buf = grown;
		}
		got = read(fd, buf + len, cap - len - 1);
		if (got < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			close(fd);
			return NULL;
		}
		if (!got)
			break;
		len += (size_t)got;
	}
	close(fd);
	buf[len] = '\0';
	return buf;
}

/* 每行就地切成「名字 + 依赖」，登记到索引表。 */
static void parse_dep_file(struct mod_ctx *ctx)
{
	char *line = ctx->dep_buf;

	while (line && *line) {
		char *end = strchr(line, '\n');
		char *colon;

		if (end)
			*end = '\0';
		colon = strchr(line, ':');
		if (colon) {
			*colon = '\0';
			if (ctx->count < MAX_MODULES) {
				struct mod_entry *entry = &ctx->entries[ctx->count];

				entry->name = line;
				entry->deps = colon + 1;
				ctx->count++;
			}
		}
		if (!end)
			break;
		line = end + 1;
	}
}

static struct mod_entry *find_entry(struct mod_ctx *ctx, const char *name)
{
	unsigned int i;

	for (i = 0; i < ctx->count; i++)
		if (!strcmp(ctx->entries[i].name, name))
			return &ctx->entries[i];
	return NULL;
}

static int insmod(struct mod_ctx *ctx, const char *name)
{
	char *path = join_path(ctx->dir, name);
	int fd, ret, err;

	if (!path) {
		ctx->log("模块 %s：路径分配失败", name);
		ctx->stat.failed++;
		return -ENOMEM;
	}

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		err = errno;
		ctx->log("模块 %s 打不开：%s", name, strerror(err));
		free(path);
		ctx->stat.failed++;
		return -err;
	}
	free(path);

	/* 装载前先记一行：某个模块的 init 卡住时，最后一条就是卡住的位置。 */
	ctx->log("装载 %s", name);
	ret = (int)syscall(SYS_finit_module, fd, "", 0);
	err = errno;
	close(fd);
	if (!ret) {
		ctx->stat.loaded++;
		return 0;
	}
	if (err == EEXIST) {
		ctx->stat.present++;
		return 0;
	}

	ctx->log("模块 %s 装载失败：%s", name, strerror(err));
	ctx->stat.failed++;
	return -err;
}

/* 依赖在前，自身在后。已在位与环都在 state 上收敛。 */
static int load_entry(struct mod_ctx *ctx, struct mod_entry *entry, int depth)
{
	char *save = NULL;
	char *dep;
	int ret = 0;

	if (entry->state != MOD_NEW)
		return 0;
	if (depth > MAX_DEPTH) {
		ctx->log("模块 %s：依赖层数超过 %d，放弃", entry->name, MAX_DEPTH);
		ctx->stat.failed++;
		return -ELOOP;
	}

	entry->state = MOD_BUSY;
	for (dep = strtok_r(entry->deps, " \t", &save); dep;
	     dep = strtok_r(NULL, " \t", &save)) {
		struct mod_entry *child = find_entry(ctx, dep);

		if (!child) {
			ctx->log("模块 %s 的依赖 %s 不在 modules.dep 里",
				 entry->name, dep);
			continue;
		}
		/* 单个依赖失败不拦后续依赖，统计里已经计过数 */
		if (load_entry(ctx, child, depth + 1))
			ret = -1;
	}
	entry->state = MOD_DONE;

	if (insmod(ctx, entry->name))
		ret = -1;
	return ret;
}

struct modprobe_stat modprobe_load(const char *dir, modprobe_log log)
{
	struct mod_ctx ctx = {
		.dir = dir,
		.log = log,
	};
	char *load_buf, *path, *line;
	char *save = NULL;

	path = join_path(dir, "modules.dep");
	ctx.dep_buf = path ? read_file(path) : NULL;
	free(path);
	if (!ctx.dep_buf) {
		log("读不到 %s/modules.dep：%s", dir, strerror(errno));
		return ctx.stat;
	}
	parse_dep_file(&ctx);

	path = join_path(dir, "modules.load");
	load_buf = path ? read_file(path) : NULL;
	free(path);
	if (!load_buf) {
		log("读不到 %s/modules.load：%s", dir, strerror(errno));
		free(ctx.dep_buf);
		return ctx.stat;
	}

	for (line = strtok_r(load_buf, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		struct mod_entry *entry;

		while (*line == ' ' || *line == '\t')
			line++;
		if (!*line || *line == '#')
			continue;
		ctx.stat.requested++;
		entry = find_entry(&ctx, line);
		if (entry) {
			load_entry(&ctx, entry, 0);
		} else {
			/* modules.dep 里没有，照样试一次，依赖只能靠内核自己 */
			log("模块 %s 不在 modules.dep 里，直接装载", line);
			insmod(&ctx, line);
		}
	}

	free(load_buf);
	free(ctx.dep_buf);
	return ctx.stat;
}
