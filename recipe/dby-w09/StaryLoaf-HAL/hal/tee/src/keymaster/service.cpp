// SPDX-License-Identifier: GPL-2.0-only
#define LOG_TAG "qtee-keymaster-service"
#include <log/log.h>
#include <hidl/HidlTransportSupport.h>

#include "KeymasterDevice.h"

using android::OK;
using android::sp;
using android::status_t;
using android::hardware::configureRpcThreadpool;
using android::hardware::joinRpcThreadpool;
using strayloaf::keymaster::KeymasterDevice;

int main()
{
	sp<KeymasterDevice> device = new KeymasterDevice();

	if (!device->initialize()) {
		ALOGE("Keymaster TA 初始化失败，退出");
		return 1;
	}
	configureRpcThreadpool(1, true);
	status_t status = device->registerAsService("default");

	if (status != OK) {
		ALOGE("注册 Keymaster 4.0 服务失败: %d", static_cast<int>(status));
		return 1;
	}
	joinRpcThreadpool();
	return 0;
}
