// SPDX-License-Identifier: GPL-2.0-only
/*
 * 硬件 Keymaster 4.0 HAL 的设备实现。
 *
 * 把 HIDL IKeymasterDevice 调用翻译成 keymaster64 TA 的原始命令字与参数表；
 * 传输走 /dev/qseecom，时间与安全存储由常驻 qtee-daemon 监听者应答。
 */
#ifndef QTEE_KEYMASTER_DEVICE_H
#define QTEE_KEYMASTER_DEVICE_H

#include <android/hardware/keymaster/4.0/IKeymasterDevice.h>

#include <map>
#include <mutex>
#include <vector>

#include "qseecom_client.h"

namespace strayloaf {
namespace keymaster {

class KeymasterDevice : public android::hardware::keymaster::V4_0::IKeymasterDevice {
  public:
	KeymasterDevice();
	~KeymasterDevice() override;

	/* 打开通道、查询版本、配置补丁级别；失败时返回 false，服务不注册 */
	bool initialize();

	android::hardware::Return<void> getHardwareInfo(getHardwareInfo_cb _hidl_cb) override;
	android::hardware::Return<void> getHmacSharingParameters(
		getHmacSharingParameters_cb _hidl_cb) override;
	android::hardware::Return<void> computeSharedHmac(
		const android::hardware::hidl_vec<android::hardware::keymaster::V4_0::HmacSharingParameters>&
			params,
		computeSharedHmac_cb _hidl_cb) override;
	android::hardware::Return<void> verifyAuthorization(
		uint64_t operationHandle,
		const android::hardware::hidl_vec<
			android::hardware::keymaster::V4_0::KeyParameter>& parametersToVerify,
		const android::hardware::keymaster::V4_0::HardwareAuthToken& authToken,
		verifyAuthorization_cb _hidl_cb) override;
	android::hardware::Return<android::hardware::keymaster::V4_0::ErrorCode> addRngEntropy(
		const android::hardware::hidl_vec<uint8_t>& data) override;
	android::hardware::Return<void> generateKey(
		const android::hardware::hidl_vec<
			android::hardware::keymaster::V4_0::KeyParameter>& keyParams,
		generateKey_cb _hidl_cb) override;
	android::hardware::Return<void> getKeyCharacteristics(
		const android::hardware::hidl_vec<uint8_t>& keyBlob,
		const android::hardware::hidl_vec<uint8_t>& clientId,
		const android::hardware::hidl_vec<uint8_t>& appData,
		getKeyCharacteristics_cb _hidl_cb) override;
	android::hardware::Return<void> importKey(
		const android::hardware::hidl_vec<
			android::hardware::keymaster::V4_0::KeyParameter>& params,
		android::hardware::keymaster::V4_0::KeyFormat keyFormat,
		const android::hardware::hidl_vec<uint8_t>& keyData,
		importKey_cb _hidl_cb) override;
	android::hardware::Return<void> importWrappedKey(
		const android::hardware::hidl_vec<uint8_t>& wrappedKeyData,
		const android::hardware::hidl_vec<uint8_t>& wrappingKeyBlob,
		const android::hardware::hidl_vec<uint8_t>& maskingKey,
		const android::hardware::hidl_vec<
			android::hardware::keymaster::V4_0::KeyParameter>& unwrappingParams,
		uint64_t passwordSid, uint64_t biometricSid,
		importWrappedKey_cb _hidl_cb) override;
	android::hardware::Return<void> exportKey(
		android::hardware::keymaster::V4_0::KeyFormat exportFormat,
		const android::hardware::hidl_vec<uint8_t>& keyBlob,
		const android::hardware::hidl_vec<uint8_t>& clientId,
		const android::hardware::hidl_vec<uint8_t>& appData,
		exportKey_cb _hidl_cb) override;
	android::hardware::Return<void> attestKey(
		const android::hardware::hidl_vec<uint8_t>& keyToAttest,
		const android::hardware::hidl_vec<
			android::hardware::keymaster::V4_0::KeyParameter>& attestParams,
		attestKey_cb _hidl_cb) override;
	android::hardware::Return<void> upgradeKey(
		const android::hardware::hidl_vec<uint8_t>& keyBlobToUpgrade,
		const android::hardware::hidl_vec<
			android::hardware::keymaster::V4_0::KeyParameter>& upgradeParams,
		upgradeKey_cb _hidl_cb) override;
	android::hardware::Return<android::hardware::keymaster::V4_0::ErrorCode> deleteKey(
		const android::hardware::hidl_vec<uint8_t>& keyBlob) override;
	android::hardware::Return<android::hardware::keymaster::V4_0::ErrorCode> deleteAllKeys()
		override;
	android::hardware::Return<android::hardware::keymaster::V4_0::ErrorCode>
	destroyAttestationIds() override;
	android::hardware::Return<void> begin(
		android::hardware::keymaster::V4_0::KeyPurpose purpose,
		const android::hardware::hidl_vec<uint8_t>& keyBlob,
		const android::hardware::hidl_vec<
			android::hardware::keymaster::V4_0::KeyParameter>& inParams,
		const android::hardware::keymaster::V4_0::HardwareAuthToken& authToken,
		begin_cb _hidl_cb) override;
	android::hardware::Return<void> update(
		uint64_t operationHandle,
		const android::hardware::hidl_vec<
			android::hardware::keymaster::V4_0::KeyParameter>& inParams,
		const android::hardware::hidl_vec<uint8_t>& input,
		const android::hardware::keymaster::V4_0::HardwareAuthToken& authToken,
		const android::hardware::keymaster::V4_0::VerificationToken& verificationToken,
		update_cb _hidl_cb) override;
	android::hardware::Return<void> finish(
		uint64_t operationHandle,
		const android::hardware::hidl_vec<
			android::hardware::keymaster::V4_0::KeyParameter>& inParams,
		const android::hardware::hidl_vec<uint8_t>& input,
		const android::hardware::hidl_vec<uint8_t>& signature,
		const android::hardware::keymaster::V4_0::HardwareAuthToken& authToken,
		const android::hardware::keymaster::V4_0::VerificationToken& verificationToken,
		finish_cb _hidl_cb) override;
	android::hardware::Return<android::hardware::keymaster::V4_0::ErrorCode> abort(
		uint64_t operationHandle) override;

  private:
	struct Operation {
		uint32_t purpose;
		uint32_t algorithm;
	};

	int send(const std::vector<uint8_t>& req, std::vector<uint8_t>* rsp);
	bool configure();

	struct qseecom q_;
	uint32_t app_id_ = 0;
	std::mutex mutex_;
	std::map<uint64_t, Operation> operations_;
};

}  // namespace keymaster
}  // namespace strayloaf

#endif  // QTEE_KEYMASTER_DEVICE_H
