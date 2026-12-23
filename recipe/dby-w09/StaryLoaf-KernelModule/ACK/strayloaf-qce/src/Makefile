# SPDX-License-Identifier: GPL-2.0-only
ccflags-y += -DCONFIG_CRYPTO_DEV_QCE_SHA=1 -DCONFIG_CRYPTO_DEV_QCE_SKCIPHER=1 \
	-DCONFIG_CRYPTO_DEV_QCE_AEAD=1 -DCONFIG_CRYPTO_DEV_QCE_SW_MAX_LEN=512

obj-m += qcrypto.o
qcrypto-y := core.o common.o dma.o sha.o skcipher.o aead.o
