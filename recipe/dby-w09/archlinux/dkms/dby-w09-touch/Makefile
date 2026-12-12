# 复合模块经子目录构建：模块名与 .ko 都取自子目录 Makefile 里的 novatek-n9z。
# 直接写 obj-m += drivers/input/touchscreen/novatek-n9z.o 时，kbuild 会把整条路径当成
# 模块名写进 -DKBUILD_MODNAME，编译阶段即失败。
obj-m += drivers/input/touchscreen/
