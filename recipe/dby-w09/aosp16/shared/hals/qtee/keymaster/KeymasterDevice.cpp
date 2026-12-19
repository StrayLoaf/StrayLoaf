// SPDX-License-Identifier: GPL-2.0-only
/*
 * 硬件 Keymaster 4.0 HAL 实现。
 *
 * TA 协议是 QTI keymaster64 的私有命令字：请求头为小端 32 位字，参数表每项
 * 12 字节；二进制参数的数据放在参数表之后的间接区，描述符保存相对参数表起点
 * 的偏移。应答首字是 TA 状态码（负数即 keymaster_error_t），其余按命令解析。
 */
#define LOG_TAG "qtee-keymaster"
#include <log/log.h>

#include "KeymasterDevice.h"

#include <arpa/inet.h>
#include <errno.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace strayloaf {
namespace keymaster {

using android::hardware::hidl_string;
using android::hardware::hidl_vec;
using android::hardware::Return;
using android::hardware::Void;
using android::hardware::keymaster::V4_0::ErrorCode;
using android::hardware::keymaster::V4_0::HardwareAuthToken;
using android::hardware::keymaster::V4_0::HmacSharingParameters;
using android::hardware::keymaster::V4_0::KeyCharacteristics;
using android::hardware::keymaster::V4_0::KeyFormat;
using android::hardware::keymaster::V4_0::KeyParameter;
using android::hardware::keymaster::V4_0::KeyPurpose;
using android::hardware::keymaster::V4_0::SecurityLevel;
using android::hardware::keymaster::V4_0::Tag;
using android::hardware::keymaster::V4_0::VerificationToken;

namespace {

constexpr uint32_t kCmdGenerate = 0x108;
constexpr uint32_t kCmdGetCharacteristics = 0x109;
constexpr uint32_t kCmdImport = 0x10b;
constexpr uint32_t kCmdExport = 0x10c;
constexpr uint32_t kCmdDelete = 0x10d;
constexpr uint32_t kCmdDeleteAll = 0x10e;
constexpr uint32_t kCmdBegin = 0x10f;
constexpr uint32_t kCmdUpdate = 0x111;
constexpr uint32_t kCmdFinish = 0x112;
constexpr uint32_t kCmdAbort = 0x113;
constexpr uint32_t kCmdUpgrade = 0x114;
constexpr uint32_t kCmdAttest = 0x115;
constexpr uint32_t kCmdConfigure = 0x116;
constexpr uint32_t kCmdVerifyAuthorization = 0x118;
constexpr uint32_t kCmdGetVersion = 0x200;
constexpr uint32_t kCmdNegotiate = 0x207;
constexpr uint32_t kCmdDestroyIds = 0x20b;
constexpr uint32_t kCmdGetHmacSharing = 0x20e;
constexpr uint32_t kCmdComputeSharedHmac = 0x20f;
constexpr uint32_t kCmdDateSupport = 0x215;

constexpr uint32_t kTagPurpose = 0x20000001;
constexpr uint32_t kTagAlgorithm = 0x10000002;
constexpr uint32_t kTagKeySize = 0x30000003;
constexpr uint32_t kTagBlockMode = 0x20000004;
constexpr uint32_t kTagDigest = 0x20000005;
constexpr uint32_t kTagPadding = 0x20000006;
constexpr uint32_t kTagCallerNonce = 0x70000007;
constexpr uint32_t kTagMinMacLength = 0x30000008;
constexpr uint32_t kTagEcCurve = 0x1000000a;
constexpr uint32_t kTagRsaExponent = 0x500000c8;
constexpr uint32_t kTagIncludeUniqueId = 0x700000ca;
constexpr uint32_t kTagBlobUsage = 0x1000012d;
constexpr uint32_t kTagMinSecondsBetweenOps = 0x30000193;
constexpr uint32_t kTagMaxUsesPerBoot = 0x30000194;
constexpr uint32_t kTagAllUsers = 0x700001f4;
constexpr uint32_t kTagUserSecureId = 0xa00001f6;
constexpr uint32_t kTagNoAuthRequired = 0x700001f7;
constexpr uint32_t kTagUserAuthType = 0x100001f8;
constexpr uint32_t kTagAuthTimeout = 0x300001f9;
constexpr uint32_t kTagAllowWhileOnBody = 0x700001fa;
constexpr uint32_t kTagTrustedPresence = 0x700001fb;
constexpr uint32_t kTagTrustedConfirm = 0x700001fc;
constexpr uint32_t kTagUnlockedDevice = 0x700001fd;
constexpr uint32_t kTagAllApplications = 0x70000258;
constexpr uint32_t kTagExportable = 0x7000025a;
constexpr uint32_t kTagCreationDatetime = 0x600002bd;
constexpr uint32_t kTagOrigin = 0x100002be;
constexpr uint32_t kTagRollbackResistanceOld = 0x7000012f;
constexpr uint32_t kTagRollbackResistant = 0x700002bf;
constexpr uint32_t kTagOsVersion = 0x300002c1;
constexpr uint32_t kTagOsPatchlevel = 0x300002c2;
constexpr uint32_t kTagVendorPatchlevel = 0x300002ce;
constexpr uint32_t kTagBootPatchlevel = 0x300002cf;
constexpr uint32_t kTagHardwareType = 0x10000130;
constexpr uint32_t kTagActiveDatetime = 0x60000190;
constexpr uint32_t kTagOriginationExpire = 0x60000191;
constexpr uint32_t kTagUsageExpire = 0x60000192;
constexpr uint32_t kTagUserId = 0x300001f5;
constexpr uint32_t kTagNonce = 0x900003e9;
constexpr uint32_t kTagAuthToken = 0x900003ea;

constexpr uint32_t kMaxTransfer = 40960;
constexpr size_t kUpdateInputCap = 16384;
constexpr size_t kBlobMinSize = 0x18b;
constexpr uint64_t kBlobVersionWithExt = 0x0000000400000001ULL;

uint32_t rd32(const uint8_t* p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

uint64_t rd64(const uint8_t* p)
{
	uint64_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

void wr32(uint8_t* p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

void wr64(uint8_t* p, uint64_t v)
{
	memcpy(p, &v, sizeof(v));
}

void append32(std::vector<uint8_t>& out, uint32_t v)
{
	size_t off = out.size();

	out.resize(off + 4);
	wr32(out.data() + off, v);
}

void append64(std::vector<uint8_t>& out, uint64_t v)
{
	size_t off = out.size();

	out.resize(off + 8);
	wr64(out.data() + off, v);
}

void appendBytes(std::vector<uint8_t>& out, const void* data, size_t len)
{
	if (!len)
		return;
	const uint8_t* p = static_cast<const uint8_t*>(data);
	size_t off = out.size();

	out.resize(off + len);
	memcpy(out.data() + off, p, len);
}

KeyParameter makeU32(uint32_t tag, uint32_t value)
{
	KeyParameter p{};

	p.tag = static_cast<Tag>(tag);
	p.f.integer = value;
	return p;
}

KeyParameter makeU64(uint32_t tag, uint64_t value)
{
	KeyParameter p{};

	p.tag = static_cast<Tag>(tag);
	if ((tag >> 28) == 6)
		p.f.dateTime = value;
	else
		p.f.longInteger = value;
	return p;
}

KeyParameter makeBool(uint32_t tag)
{
	KeyParameter p{};

	p.tag = static_cast<Tag>(tag);
	p.f.boolValue = true;
	return p;
}

KeyParameter makeBytes(uint32_t tag, const uint8_t* data, size_t len)
{
	KeyParameter p{};

	p.tag = static_cast<Tag>(tag);
	p.blob.resize(len);
	if (len)
		memcpy(p.blob.data(), data, len);
	return p;
}

hidl_vec<uint8_t> toHidlVec(const std::vector<uint8_t>& data)
{
	hidl_vec<uint8_t> out;

	out.resize(data.size());
	if (!data.empty())
		memcpy(out.data(), data.data(), data.size());
	return out;
}

hidl_vec<KeyParameter> toHidlVec(const std::vector<KeyParameter>& params)
{
	hidl_vec<KeyParameter> out;

	out.resize(params.size());
	for (size_t i = 0; i < params.size(); i++)
		out[i] = params[i];
	return out;
}

std::vector<uint8_t> authTokenToBlob(const HardwareAuthToken& token)
{
	std::vector<uint8_t> out(69, 0);
	uint32_t type = htonl(static_cast<uint32_t>(token.authenticatorType));
	uint64_t ts = static_cast<uint64_t>(token.timestamp);
	uint8_t ts_be[8];

	for (size_t i = 0; i < 8; i++)
		ts_be[i] = static_cast<uint8_t>(ts >> (56 - i * 8));

	out[0] = 0;
	memcpy(out.data() + 1, &token.challenge, 8);
	memcpy(out.data() + 9, &token.userId, 8);
	memcpy(out.data() + 17, &token.authenticatorId, 8);
	memcpy(out.data() + 25, &type, 4);
	memcpy(out.data() + 29, ts_be, 8);
	if (token.mac.size() == 32)
		memcpy(out.data() + 37, token.mac.data(), 32);
	return out;
}

void appendAuthTokenParam(std::vector<KeyParameter>& params, const HardwareAuthToken& token)
{
	std::vector<uint8_t> blob = authTokenToBlob(token);

	KeyParameter p;

	p.tag = static_cast<Tag>(kTagAuthToken);
	p.blob.resize(blob.size());
	memcpy(p.blob.data(), blob.data(), blob.size());
	params.push_back(p);
}

struct SerializedParams {
	std::vector<uint8_t> table;
	std::vector<uint8_t> blobs;
	uint32_t count = 0;
};

/* 把 HIDL 参数表编码成 TA 线格式；二进制参数的数据先放 blobs，偏移相对 table 起点。 */
bool serializeParams(const std::vector<KeyParameter>& params, SerializedParams* out,
		     int32_t* error)
{
	std::vector<const KeyParameter*> items;

	items.reserve(params.size());
	for (const KeyParameter& param : params) {
		uint32_t tag = static_cast<uint32_t>(param.tag);
		uint32_t type = tag >> 28;

		if (type == 0)
			continue;
		if (type == 7 && !param.f.boolValue)
			continue;
		if (type > 10) {
			*error = -40;
			return false;
		}
		items.push_back(&param);
	}

	size_t table_size = items.size() * 12;
	if (table_size > kMaxTransfer) {
		*error = -21;
		return false;
	}
	out->table.assign(table_size, 0);
	out->blobs.clear();
	out->count = static_cast<uint32_t>(items.size());

	for (size_t i = 0; i < items.size(); i++) {
		const KeyParameter* param = items[i];
		uint32_t tag = static_cast<uint32_t>(param->tag);
		uint32_t type = tag >> 28;
		uint8_t* desc = out->table.data() + i * 12;

		wr32(desc, tag);
		switch (type) {
		case 1:
		case 2:
		case 3:
		case 4:
			wr32(desc + 4, param->f.integer);
			break;
		case 5:
			wr64(desc + 4, param->f.longInteger);
			break;
		case 6:
			wr64(desc + 4, param->f.dateTime);
			break;
		case 7:
			desc[4] = 1;
			break;
		case 8:
		case 9: {
			uint32_t offset = static_cast<uint32_t>(table_size + out->blobs.size());
			uint32_t len = static_cast<uint32_t>(param->blob.size());

			if (table_size + out->blobs.size() + param->blob.size() > kMaxTransfer) {
				*error = -21;
				return false;
			}
			wr32(desc + 4, offset);
			wr32(desc + 8, len);
			appendBytes(out->blobs, param->blob.data(), len);
			break;
		}
		case 10:
			wr64(desc + 4, param->f.longInteger);
			break;
		default:
			break;
		}
	}

	return true;
}

void appendSerialized(std::vector<uint8_t>& req, const SerializedParams& params)
{
	appendBytes(req, params.table.data(), params.table.size());
	appendBytes(req, params.blobs.data(), params.blobs.size());
}

/* ---------- ECDSA DER 与 TA 内部 r/s 表示转换 ---------- */

bool readDerTlv(const uint8_t* buf, size_t len, size_t* pos, uint8_t want_tag,
		const uint8_t** data, size_t* dlen)
{
	if (*pos + 2 > len || buf[*pos] != want_tag)
		return false;
	*pos += 1;
	uint8_t first = buf[*pos];

	*pos += 1;
	if (first < 0x80) {
		*dlen = first;
	} else {
		size_t n = first & 0x7f;

		if (n == 0 || n > 4 || *pos + n > len)
			return false;
		*dlen = 0;
		for (size_t i = 0; i < n; i++)
			*dlen = (*dlen << 8) | buf[(*pos)++];
	}
	if (*pos + *dlen > len)
		return false;
	*data = buf + *pos;
	*pos += *dlen;
	return true;
}

/* 解析 DER ECDSA 签名，去掉 INTEGER 前导零，返回 r/s 的最小字节形式。 */
bool derSigToRs(const uint8_t* sig, size_t len, std::vector<uint8_t>* r,
		std::vector<uint8_t>* s)
{
	size_t pos = 0;
	const uint8_t* seq_data = nullptr;
	size_t seq_len = 0;

	if (!readDerTlv(sig, len, &pos, 0x30, &seq_data, &seq_len) || pos != len)
		return false;

	size_t inner = 0;
	const uint8_t* r_data = nullptr;
	size_t r_len = 0;
	const uint8_t* s_data = nullptr;
	size_t s_len = 0;

	if (!readDerTlv(seq_data, seq_len, &inner, 0x02, &r_data, &r_len))
		return false;
	if (!readDerTlv(seq_data, seq_len, &inner, 0x02, &s_data, &s_len))
		return false;
	if (inner != seq_len || r_len == 0 || s_len == 0)
		return false;

	while (r_len > 0 && *r_data == 0) {
		r_data++;
		r_len--;
	}
	while (s_len > 0 && *s_data == 0) {
		s_data++;
		s_len--;
	}
	if (r_len == 0 || s_len == 0)
		return false;
	r->assign(r_data, r_data + r_len);
	s->assign(s_data, s_data + s_len);
	return true;
}

void appendDerInteger(std::vector<uint8_t>& out, const uint8_t* data, size_t len)
{
	while (len > 0 && *data == 0) {
		data++;
		len--;
	}
	bool pad = len > 0 && (data[0] & 0x80);
	size_t total = len + (pad ? 1 : 0);

	out.push_back(0x02);
	if (total < 0x80) {
		out.push_back(static_cast<uint8_t>(total));
	} else {
		out.push_back(0x81);
		out.push_back(static_cast<uint8_t>(total));
	}
	if (pad)
		out.push_back(0);
	if (len)
		out.insert(out.end(), data, data + len);
}

/* TA 输出的是两段拼接的 r||s，HIDL 要 DER；两段长度相等，按一半切分。 */
bool rawSigToDer(const uint8_t* raw, size_t len, std::vector<uint8_t>* der)
{
	if (len == 0 || (len & 1))
		return false;
	size_t half = len / 2;
	std::vector<uint8_t> body;

	appendDerInteger(body, raw, half);
	appendDerInteger(body, raw + half, half);
	der->clear();
	der->push_back(0x30);
	if (body.size() < 0x80) {
		der->push_back(static_cast<uint8_t>(body.size()));
	} else {
		der->push_back(0x81);
		der->push_back(static_cast<uint8_t>(body.size()));
	}
	der->insert(der->end(), body.begin(), body.end());
	return true;
}

/* ---------- 密钥 blob 特性解析 ---------- */

void addEnumRep(std::vector<KeyParameter>& out, uint32_t tag, const uint8_t* p, uint32_t count,
		uint32_t max_count)
{
	for (uint32_t i = 0; i < count && i < max_count; i++)
		out.push_back(makeU32(tag, rd32(p + i * 4)));
}

bool parseBlobCharacteristics(const std::vector<uint8_t>& blob, KeyCharacteristics* out,
			      int32_t* error)
{
	if (blob.size() < kBlobMinSize || rd32(blob.data()) != 0x4b4d4b44 ||
	    rd32(blob.data() + 4) != 0) {
		*error = -33;
		return false;
	}

	uint64_t version = rd64(blob.data() + 8);
	uint32_t tee_count = rd32(blob.data() + 0x18);
	uint32_t sw_count = rd32(blob.data() + 0x111);
	const uint8_t* tee = blob.data() + 0x1c;
	const uint8_t* sw = blob.data() + 0x115;
	const uint8_t* tee2 = version >= kBlobVersionWithExt ? blob.data() + 0x13f : nullptr;
	const uint8_t* sw2 = version >= kBlobVersionWithExt ? blob.data() + 0x158 : nullptr;
	std::vector<KeyParameter> tee_params;
	std::vector<KeyParameter> sw_params;
	uint32_t expected = 0;

	uint32_t purpose_count = rd32(tee + 0x14);
	if (purpose_count > 5) {
		*error = -38;
		return false;
	}
	addEnumRep(tee_params, kTagPurpose, tee, purpose_count, 5);
	expected += purpose_count;
	if (tee[0x18]) {
		tee_params.push_back(makeU32(kTagAlgorithm, rd32(tee + 0x19)));
		expected++;
	}
	if (tee[0x1d]) {
		tee_params.push_back(makeU32(kTagKeySize, rd32(tee + 0x1e)));
		expected++;
	}
	uint32_t block_count = rd32(tee + 0x36);
	if (block_count > 5)
		block_count = 0;
	addEnumRep(tee_params, kTagBlockMode, tee + 0x22, block_count, 5);
	expected += block_count;
	uint32_t digest_count = rd32(tee + 0x5a);
	if (digest_count > 8)
		digest_count = 0;
	addEnumRep(tee_params, kTagDigest, tee + 0x3a, digest_count, 8);
	expected += digest_count;
	uint32_t padding_count = rd32(tee + 0x7e);
	if (padding_count > 8)
		padding_count = 0;
	addEnumRep(tee_params, kTagPadding, tee + 0x5e, padding_count, 8);
	expected += padding_count;
	if (tee[0x82]) {
		tee_params.push_back(makeBool(kTagCallerNonce));
		expected++;
	}
	if (tee[0x83]) {
		tee_params.push_back(makeU32(kTagMinMacLength, rd32(tee + 0x84)));
		expected++;
	}
	if (tee[0x88]) {
		tee_params.push_back(makeU32(kTagEcCurve, rd32(tee + 0x89)));
		expected++;
	}
	if (tee[0x8d]) {
		tee_params.push_back(makeU64(kTagRsaExponent, rd64(tee + 0x8e)));
		expected++;
	}
	if (tee[0x96]) {
		tee_params.push_back(makeBool(kTagIncludeUniqueId));
		expected++;
	}
	if (tee[0x97]) {
		tee_params.push_back(makeU32(kTagBlobUsage, rd32(tee + 0x98)));
		expected++;
	}
	if (tee[0x9c]) {
		tee_params.push_back(makeU32(kTagMinSecondsBetweenOps, rd32(tee + 0x9d)));
		expected++;
	}
	if (tee[0xa1]) {
		tee_params.push_back(makeU32(kTagMaxUsesPerBoot, rd32(tee + 0xa2)));
		expected++;
	}
	if (tee[0xa6]) {
		tee_params.push_back(makeBool(kTagAllUsers));
		expected++;
	}
	uint32_t secure_count = rd32(tee + 0xcf);
	if (secure_count > 5)
		secure_count = 0;
	for (uint32_t i = 0; i < secure_count; i++) {
		tee_params.push_back(makeU64(kTagUserSecureId, rd64(tee + 0xa7 + i * 8)));
		expected++;
	}
	if (tee[0xd3]) {
		tee_params.push_back(makeBool(kTagNoAuthRequired));
		expected++;
	}
	if (tee[0xd4]) {
		tee_params.push_back(makeU32(kTagUserAuthType, rd32(tee + 0xd5)));
		expected++;
	}
	if (tee[0xd9]) {
		tee_params.push_back(makeU32(kTagAuthTimeout, rd32(tee + 0xda)));
		expected++;
	}
	if (tee[0xde]) {
		tee_params.push_back(makeBool(kTagAllApplications));
		expected++;
	}
	if (tee[0xdf]) {
		tee_params.push_back(makeBool(kTagExportable));
		expected++;
	}
	if (tee[0xe0]) {
		tee_params.push_back(makeU32(kTagOrigin, rd32(tee + 0xe1)));
		expected++;
	}
	if (tee[0xe5]) {
		tee_params.push_back(makeBool(tee2 ? kTagRollbackResistant :
						       kTagRollbackResistanceOld));
		expected++;
	}
	if (tee[0xe6]) {
		tee_params.push_back(makeU32(kTagOsVersion, rd32(tee + 0xe7)));
		expected++;
	}
	if (tee[0xeb]) {
		tee_params.push_back(makeU32(kTagOsPatchlevel, rd32(tee + 0xec)));
		expected++;
	}
	if (tee2) {
		tee_params.push_back(makeU32(kTagHardwareType, rd32(tee2)));
		expected++;
		if (tee2[4]) {
			tee_params.push_back(makeBool(kTagTrustedPresence));
			expected++;
		}
		if (tee2[5]) {
			tee_params.push_back(makeBool(kTagTrustedConfirm));
			expected++;
		}
		if (tee2[0x0a]) {
			tee_params.push_back(makeU32(kTagVendorPatchlevel, rd32(tee2 + 6)));
			expected++;
		}
		if (tee2[0x0f]) {
			tee_params.push_back(makeU32(kTagBootPatchlevel, rd32(tee2 + 0x0b)));
			expected++;
		}
	}
	if (expected != tee_count) {
		*error = -38;
		return false;
	}

	expected = 0;
	if (sw[0]) {
		sw_params.push_back(makeU64(kTagActiveDatetime, rd64(sw + 1)));
		expected++;
	}
	if (sw[9]) {
		sw_params.push_back(makeU64(kTagOriginationExpire, rd64(sw + 10)));
		expected++;
	}
	if (sw[0x12]) {
		sw_params.push_back(makeU64(kTagUsageExpire, rd64(sw + 0x13)));
		expected++;
	}
	if (sw[0x1b]) {
		sw_params.push_back(makeU32(kTagUserId, rd32(sw + 0x1c)));
		expected++;
	}
	if (sw[0x20]) {
		sw_params.push_back(makeBool(kTagAllowWhileOnBody));
		expected++;
	}
	if (sw[0x21]) {
		sw_params.push_back(makeU64(kTagCreationDatetime, rd64(sw + 0x22)));
		expected++;
	}
	if (sw2 && sw2[0]) {
		sw_params.push_back(makeBool(kTagUnlockedDevice));
		expected++;
	}
	if (expected != sw_count) {
		*error = -38;
		return false;
	}

	out->hardwareEnforced = toHidlVec(tee_params);
	out->softwareEnforced = toHidlVec(sw_params);
	return true;
}

std::string waitProperty(const char* name)
{
	char value[PROP_VALUE_MAX];

	for (int i = 0; i < 100; i++) {
		int len = __system_property_get(name, value);

		if (len > 0)
			return std::string(value, len);
		usleep(50000);
	}
	return "";
}

uint32_t parseOsVersion(const std::string& release)
{
	uint32_t major = 0, minor = 0, sub = 0;
	size_t pos = 0;
	int field = 0;

	while (pos < release.size()) {
		if (release[pos] == '.') {
			field++;
			pos++;
			continue;
		}
		if (release[pos] < '0' || release[pos] > '9')
			break;
		uint32_t v = 0;

		while (pos < release.size() && release[pos] >= '0' && release[pos] <= '9') {
			v = v * 10 + (release[pos] - '0');
			pos++;
		}
		if (field == 0)
			major = v;
		else if (field == 1)
			minor = v;
		else if (field == 2)
			sub = v;
		else
			break;
		field++;
	}
	return major * 10000 + minor * 100 + sub;
}

uint32_t parsePatchLevel(const std::string& patch)
{
	uint32_t year = 0, month = 0;
	size_t i = 0;

	while (i < patch.size() && patch[i] >= '0' && patch[i] <= '9' && year < 10000)
		year = year * 10 + (patch[i++] - '0');
	if (year < 1000)
		return 0;
	if (i < patch.size() && patch[i] == '-')
		i++;
	while (i < patch.size() && patch[i] >= '0' && patch[i] <= '9' && month < 100)
		month = month * 10 + (patch[i++] - '0');
	return year * 100 + month;
}

void fillTm(uint8_t* p, uint64_t ms)
{
	time_t sec = static_cast<time_t>(ms / 1000);
	struct tm tm;

	if (ms == UINT64_MAX)
		sec = static_cast<time_t>(-1);
	if (!gmtime_r(&sec, &tm)) {
		memset(p, 0, 24);
		return;
	}
	wr32(p + 0, static_cast<uint32_t>(tm.tm_sec));
	wr32(p + 4, static_cast<uint32_t>(tm.tm_min));
	wr32(p + 8, static_cast<uint32_t>(tm.tm_hour));
	wr32(p + 12, static_cast<uint32_t>(tm.tm_mday));
	wr32(p + 16, static_cast<uint32_t>(tm.tm_mon + 1));
	wr32(p + 20, static_cast<uint32_t>(tm.tm_year + 1900));
}

}  // namespace

KeymasterDevice::KeymasterDevice()
{
	memset(&q_, 0, sizeof(q_));
	q_.fd = -1;
}

KeymasterDevice::~KeymasterDevice()
{
	qseecom_close(&q_);
}

int KeymasterDevice::send(const std::vector<uint8_t>& req, std::vector<uint8_t>* rsp)
{
	int last = 0;

	rsp->assign(kMaxTransfer, 0);
	for (int attempt = 0; attempt < 6; attempt++) {
		last = qseecom_send(&q_, app_id_, req.data(), static_cast<uint32_t>(req.size()),
				    rsp->data(), static_cast<uint32_t>(rsp->size()), nullptr);
		if (!last)
			return 0;
		if (last == -EINVAL) {
			usleep(50000);
			continue;
		}
		if (last == -ENODEV && attempt < 40) {
			usleep(25000);
			continue;
		}
		break;
	}
	ALOGE("TA 请求失败: %d (%s)", last, strerror(-last));
	return last;
}

bool KeymasterDevice::initialize()
{
	for (int attempt = 0; attempt < 100; attempt++) {
		if (!qseecom_open(&q_, "/dev/qseecom"))
			break;
		usleep(50000);
	}
	if (q_.fd < 0) {
		ALOGE("打开 /dev/qseecom 失败");
		return false;
	}
	if (qseecom_lookup(&q_, "keymaster64", &app_id_)) {
		ALOGE("查询 keymaster64 失败");
		return false;
	}

	/* 0x200 取版本；首条请求在部分启动轮次会被 TZ 以 -EINVAL 退回，send 已重试 */
	std::vector<uint8_t> rsp;

	std::vector<uint8_t> req;

	append32(req, kCmdGetVersion);
	if (send(req, &rsp) || static_cast<int32_t>(rd32(rsp.data())) != 0) {
		ALOGE("TA 版本查询失败");
		return false;
	}
	ALOGI("Keymaster TA API %u.%u TA %u.%u", rd32(rsp.data() + 4), rd32(rsp.data() + 8),
	      rd32(rsp.data() + 12), rd32(rsp.data() + 16));

	req.clear();
	append32(req, kCmdNegotiate);
	append32(req, 4);
	append32(req, 5);
	append32(req, 4);
	append32(req, 5);
	append32(req, 0);
	if (send(req, &rsp) || static_cast<int32_t>(rd32(rsp.data())) != 0) {
		ALOGE("TA 版本协商失败");
		return false;
	}

	if (!configure())
		return false;

	req.clear();
	append32(req, kCmdDateSupport);
	append32(req, 0);
	append32(req, 0);
	if (!send(req, &rsp))
		ALOGI("Keymaster 日期支持状态: %d", static_cast<int32_t>(rd32(rsp.data())));
	return true;
}

bool KeymasterDevice::configure()
{
	std::string release = waitProperty("ro.build.version.release");
	std::string patch = waitProperty("ro.build.version.security_patch");
	std::string vendor_patch = waitProperty("ro.vendor.build.security_patch");
	uint32_t os_version = parseOsVersion(release);
	uint32_t os_patch = parsePatchLevel(patch);
	uint32_t vendor_level = parsePatchLevel(vendor_patch);
	std::vector<KeyParameter> params;
	std::vector<uint8_t> req, rsp;
	SerializedParams serialized;
	int32_t error = 0;

	if (!os_version)
		os_version = 160000;
	if (!os_patch)
		os_patch = 202601;
	if (!vendor_level)
		vendor_level = os_patch;
	ALOGI("Keymaster 配置 release=%s os=%u patch=%u vendor=%u", release.c_str(), os_version,
	      os_patch, vendor_level);

	params.push_back(makeU32(kTagOsVersion, os_version));
	params.push_back(makeU32(kTagOsPatchlevel, os_patch));
	params.push_back(makeU32(kTagVendorPatchlevel, vendor_level));
	if (!serializeParams(params, &serialized, &error)) {
		ALOGE("配置参数序列化失败: %d", error);
		return false;
	}
	append32(req, kCmdConfigure);
	append32(req, 12);
	append32(req, serialized.count);
	appendSerialized(req, serialized);
	if (send(req, &rsp)) {
		ALOGE("TA 配置请求失败");
		return false;
	}
	int32_t status = static_cast<int32_t>(rd32(rsp.data()));

	if (status != 0) {
		ALOGE("TA 配置返回 %d", status);
		return false;
	}
	ALOGD("Keymaster 配置完成");
	return true;
}

Return<void> KeymasterDevice::getHardwareInfo(getHardwareInfo_cb _hidl_cb)
{
	_hidl_cb(SecurityLevel::TRUSTED_ENVIRONMENT, hidl_string("StrayLoafKeymaster4"),
		 hidl_string("StrayLoaf"));
	return Void();
}

Return<void> KeymasterDevice::getHmacSharingParameters(getHmacSharingParameters_cb _hidl_cb)
{
	std::vector<uint8_t> req, rsp;

	append32(req, kCmdGetHmacSharing);
	if (send(req, &rsp)) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, HmacSharingParameters());
		return Void();
	}
	int32_t status = static_cast<int32_t>(rd32(rsp.data()));

	if (status != 0) {
		_hidl_cb(static_cast<ErrorCode>(status), HmacSharingParameters());
		return Void();
	}
	HmacSharingParameters params;

	params.seed.resize(32);
	memcpy(params.seed.data(), rsp.data() + 4, 32);
	memcpy(params.nonce.data(), rsp.data() + 36, 32);
	_hidl_cb(ErrorCode::OK, params);
	return Void();
}

Return<void> KeymasterDevice::computeSharedHmac(
	const hidl_vec<HmacSharingParameters>& params, computeSharedHmac_cb _hidl_cb)
{
	std::vector<uint8_t> req, rsp;

	append32(req, kCmdComputeSharedHmac);
	append32(req, 12);
	append32(req, static_cast<uint32_t>(params.size()));
	for (size_t i = 0; i < params.size(); i++) {
		uint8_t block[64] = {};

		size_t len = std::min<size_t>(params[i].seed.size(), 32);

		if (len)
			memcpy(block, params[i].seed.data(), len);
		memcpy(block + 32, params[i].nonce.data(), 32);
		appendBytes(req, block, sizeof(block));
	}
	if (send(req, &rsp)) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, hidl_vec<uint8_t>());
		return Void();
	}
	int32_t status = static_cast<int32_t>(rd32(rsp.data()));

	if (status != 0) {
		_hidl_cb(static_cast<ErrorCode>(status), hidl_vec<uint8_t>());
		return Void();
	}
	_hidl_cb(ErrorCode::OK, toHidlVec(std::vector<uint8_t>(rsp.begin() + 4, rsp.begin() + 36)));
	return Void();
}

Return<void> KeymasterDevice::verifyAuthorization(
	uint64_t operationHandle, const hidl_vec<KeyParameter>&, const HardwareAuthToken&,
	verifyAuthorization_cb _hidl_cb)
{
	std::vector<uint8_t> req, rsp;

	append32(req, kCmdVerifyAuthorization);
	append64(req, operationHandle);
	if (send(req, &rsp)) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, VerificationToken());
		return Void();
	}
	int32_t status = static_cast<int32_t>(rd32(rsp.data()));

	VerificationToken token;

	if (status != 0) {
		_hidl_cb(static_cast<ErrorCode>(status), token);
		return Void();
	}
	token.challenge = rd64(rsp.data() + 4);
	token.timestamp = rd64(rsp.data() + 12);
	token.securityLevel = static_cast<SecurityLevel>(rd32(rsp.data() + 20));
	std::vector<uint8_t> mac(rsp.begin() + 24, rsp.begin() + 56);

	token.mac = toHidlVec(mac);
	_hidl_cb(ErrorCode::OK, token);
	return Void();
}

Return<ErrorCode> KeymasterDevice::addRngEntropy(const hidl_vec<uint8_t>& data)
{
	if (data.size() > 2048)
		return ErrorCode::INVALID_INPUT_LENGTH;
	return ErrorCode::OK;
}

Return<void> KeymasterDevice::generateKey(const hidl_vec<KeyParameter>& keyParams,
					  generateKey_cb _hidl_cb)
{
	std::vector<uint8_t> req, rsp;
	SerializedParams serialized;
	std::vector<KeyParameter> params(keyParams.begin(), keyParams.end());
	int32_t error = 0;

	if (!serializeParams(params, &serialized, &error)) {
		_hidl_cb(static_cast<ErrorCode>(error), hidl_vec<uint8_t>(), KeyCharacteristics());
		return Void();
	}
	append32(req, kCmdGenerate);
	append32(req, 12);
	append32(req, serialized.count);
	appendSerialized(req, serialized);
	if (send(req, &rsp)) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, hidl_vec<uint8_t>(), KeyCharacteristics());
		return Void();
	}
	int32_t status = static_cast<int32_t>(rd32(rsp.data()));

	if (status != 0) {
		_hidl_cb(static_cast<ErrorCode>(status), hidl_vec<uint8_t>(), KeyCharacteristics());
		return Void();
	}
	uint32_t offset = rd32(rsp.data() + 8);
	uint32_t len = rd32(rsp.data() + 12);

	if (offset + len > rsp.size()) {
		_hidl_cb(ErrorCode::INVALID_KEY_BLOB, hidl_vec<uint8_t>(), KeyCharacteristics());
		return Void();
	}
	std::vector<uint8_t> blob(rsp.begin() + offset, rsp.begin() + offset + len);
	KeyCharacteristics chars;

	if (!parseBlobCharacteristics(blob, &chars, &error)) {
		_hidl_cb(static_cast<ErrorCode>(error), hidl_vec<uint8_t>(), KeyCharacteristics());
		return Void();
	}
	_hidl_cb(ErrorCode::OK, toHidlVec(blob), chars);
	return Void();
}

Return<void> KeymasterDevice::getKeyCharacteristics(const hidl_vec<uint8_t>& keyBlob,
						    const hidl_vec<uint8_t>& clientId,
						    const hidl_vec<uint8_t>& appData,
						    getKeyCharacteristics_cb _hidl_cb)
{
	std::vector<uint8_t> req, rsp;

	append32(req, kCmdGetCharacteristics);
	append32(req, 28);
	append32(req, static_cast<uint32_t>(keyBlob.size()));
	append32(req, 0);
	append32(req, 0);
	append32(req, 0);
	append32(req, 0);
	appendBytes(req, keyBlob.data(), keyBlob.size());
	if (clientId.size()) {
		wr32(req.data() + 12, static_cast<uint32_t>(req.size()));
		wr32(req.data() + 16, static_cast<uint32_t>(clientId.size()));
		appendBytes(req, clientId.data(), clientId.size());
	}
	if (appData.size()) {
		wr32(req.data() + 20, static_cast<uint32_t>(req.size()));
		wr32(req.data() + 24, static_cast<uint32_t>(appData.size()));
		appendBytes(req, appData.data(), appData.size());
	}
	if (send(req, &rsp)) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, KeyCharacteristics());
		return Void();
	}
	int32_t status = static_cast<int32_t>(rd32(rsp.data()));

	if (status != 0) {
		_hidl_cb(static_cast<ErrorCode>(status), KeyCharacteristics());
		return Void();
	}
	std::vector<uint8_t> blob(keyBlob.begin(), keyBlob.end());
	KeyCharacteristics chars;
	int32_t error = 0;

	if (!parseBlobCharacteristics(blob, &chars, &error)) {
		_hidl_cb(static_cast<ErrorCode>(error), KeyCharacteristics());
		return Void();
	}
	_hidl_cb(ErrorCode::OK, chars);
	return Void();
}

Return<void> KeymasterDevice::importKey(const hidl_vec<KeyParameter>& params,
					KeyFormat keyFormat, const hidl_vec<uint8_t>& keyData,
					importKey_cb _hidl_cb)
{
	std::vector<KeyParameter> param_list(params.begin(), params.end());
	std::vector<uint8_t> req, rsp;
	SerializedParams serialized;
	int32_t error = 0;

	if (!serializeParams(param_list, &serialized, &error)) {
		_hidl_cb(static_cast<ErrorCode>(error), hidl_vec<uint8_t>(), KeyCharacteristics());
		return Void();
	}
	append32(req, kCmdImport);
	append32(req, static_cast<uint32_t>(keyFormat));
	append32(req, 24);
	append32(req, serialized.count);
	append32(req, static_cast<uint32_t>(24 + serialized.table.size() +
					    serialized.blobs.size()));
	append32(req, static_cast<uint32_t>(keyData.size()));
	appendSerialized(req, serialized);
	appendBytes(req, keyData.data(), keyData.size());
	if (send(req, &rsp)) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, hidl_vec<uint8_t>(), KeyCharacteristics());
		return Void();
	}
	int32_t status = static_cast<int32_t>(rd32(rsp.data()));

	if (status != 0) {
		_hidl_cb(static_cast<ErrorCode>(status), hidl_vec<uint8_t>(), KeyCharacteristics());
		return Void();
	}
	uint32_t offset = rd32(rsp.data() + 8);
	uint32_t len = rd32(rsp.data() + 12);

	if (offset + len > rsp.size()) {
		_hidl_cb(ErrorCode::INVALID_KEY_BLOB, hidl_vec<uint8_t>(), KeyCharacteristics());
		return Void();
	}
	std::vector<uint8_t> blob(rsp.begin() + offset, rsp.begin() + offset + len);
	KeyCharacteristics chars;

	if (!parseBlobCharacteristics(blob, &chars, &error)) {
		_hidl_cb(static_cast<ErrorCode>(error), hidl_vec<uint8_t>(), KeyCharacteristics());
		return Void();
	}
	_hidl_cb(ErrorCode::OK, toHidlVec(blob), chars);
	return Void();
}

Return<void> KeymasterDevice::importWrappedKey(const hidl_vec<uint8_t>&, const hidl_vec<uint8_t>&,
					       const hidl_vec<uint8_t>&,
					       const hidl_vec<KeyParameter>&, uint64_t, uint64_t,
					       importWrappedKey_cb _hidl_cb)
{
	_hidl_cb(ErrorCode::UNIMPLEMENTED, hidl_vec<uint8_t>(), KeyCharacteristics());
	return Void();
}

Return<void> KeymasterDevice::exportKey(KeyFormat exportFormat, const hidl_vec<uint8_t>& keyBlob,
					const hidl_vec<uint8_t>& clientId,
					const hidl_vec<uint8_t>& appData, exportKey_cb _hidl_cb)
{
	std::vector<uint8_t> req, rsp;

	append32(req, kCmdExport);
	append32(req, 32);
	append32(req, static_cast<uint32_t>(keyBlob.size()));
	append32(req, static_cast<uint32_t>(exportFormat));
	append32(req, 0);
	append32(req, 0);
	append32(req, 0);
	append32(req, 0);
	appendBytes(req, keyBlob.data(), keyBlob.size());
	if (clientId.size()) {
		wr32(req.data() + 16, static_cast<uint32_t>(req.size()));
		wr32(req.data() + 20, static_cast<uint32_t>(clientId.size()));
		appendBytes(req, clientId.data(), clientId.size());
	}
	if (appData.size()) {
		wr32(req.data() + 24, static_cast<uint32_t>(req.size()));
		wr32(req.data() + 28, static_cast<uint32_t>(appData.size()));
		appendBytes(req, appData.data(), appData.size());
	}
	if (send(req, &rsp)) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, hidl_vec<uint8_t>());
		return Void();
	}
	int32_t status = static_cast<int32_t>(rd32(rsp.data()));

	if (status != 0) {
		_hidl_cb(static_cast<ErrorCode>(status), hidl_vec<uint8_t>());
		return Void();
	}
	uint32_t offset = rd32(rsp.data() + 12);
	uint32_t len = rd32(rsp.data() + 16);

	if (offset + len > rsp.size()) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, hidl_vec<uint8_t>());
		return Void();
	}
	_hidl_cb(ErrorCode::OK,
		 toHidlVec(std::vector<uint8_t>(rsp.begin() + offset, rsp.begin() + offset + len)));
	return Void();
}

Return<void> KeymasterDevice::attestKey(const hidl_vec<uint8_t>& keyToAttest,
					const hidl_vec<KeyParameter>& attestParams,
					attestKey_cb _hidl_cb)
{
	std::vector<KeyParameter> params(attestParams.begin(), attestParams.end());
	std::vector<uint8_t> req, rsp;
	SerializedParams serialized;
	int32_t error = 0;
	uint64_t creation_ms = 0;
	uint64_t expiry_ms = UINT64_MAX;

	if (!serializeParams(params, &serialized, &error)) {
		_hidl_cb(static_cast<ErrorCode>(error), hidl_vec<hidl_vec<uint8_t>>());
		return Void();
	}
	if (keyToAttest.size() >= kBlobMinSize && rd32(keyToAttest.data()) == 0x4b4d4b44) {
		creation_ms = rd64(keyToAttest.data() + 0x116);
		uint8_t has_expire = keyToAttest[0x127];

		if (has_expire)
			expiry_ms = rd64(keyToAttest.data() + 0x128);
	}
	append32(req, kCmdAttest);
	append32(req, 92);
	append32(req, static_cast<uint32_t>(keyToAttest.size()));
	append32(req, 92);
	append32(req, serialized.count);
	req.resize(92, 0);
	/* fill_tm 写在 92 字节头的 +20 与 +56 */
	fillTm(req.data() + 20, creation_ms);
	fillTm(req.data() + 56, expiry_ms);
	wr32(req.data() + 12,
	     static_cast<uint32_t>(92 + keyToAttest.size()));
	appendBytes(req, keyToAttest.data(), keyToAttest.size());
	appendSerialized(req, serialized);
	if (send(req, &rsp)) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, hidl_vec<hidl_vec<uint8_t>>());
		return Void();
	}
	int32_t status = static_cast<int32_t>(rd32(rsp.data()));

	if (status != 0) {
		_hidl_cb(static_cast<ErrorCode>(status), hidl_vec<hidl_vec<uint8_t>>());
		return Void();
	}
	uint32_t chain_off = rd32(rsp.data() + 8);
	uint32_t entry_count = rd32(rsp.data() + 16);
	hidl_vec<hidl_vec<uint8_t>> chain;

	if (chain_off + 8 * entry_count > rsp.size()) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, chain);
		return Void();
	}
	chain.resize(entry_count);
	for (uint32_t i = 0; i < entry_count; i++) {
		const uint8_t* desc = rsp.data() + chain_off + i * 8;
		uint32_t off = rd32(desc);
		uint32_t len = rd32(desc + 4);

		if (chain_off + off + len > rsp.size()) {
			_hidl_cb(ErrorCode::UNKNOWN_ERROR, hidl_vec<hidl_vec<uint8_t>>());
			return Void();
		}
		chain[i] = toHidlVec(
			std::vector<uint8_t>(rsp.begin() + chain_off + off,
					     rsp.begin() + chain_off + off + len));
	}
	_hidl_cb(ErrorCode::OK, chain);
	return Void();
}

Return<void> KeymasterDevice::upgradeKey(const hidl_vec<uint8_t>& keyBlobToUpgrade,
					 const hidl_vec<KeyParameter>& upgradeParams,
					 upgradeKey_cb _hidl_cb)
{
	std::vector<KeyParameter> params(upgradeParams.begin(), upgradeParams.end());
	std::vector<uint8_t> req, rsp;
	SerializedParams serialized;
	int32_t error = 0;

	if (!serializeParams(params, &serialized, &error)) {
		_hidl_cb(static_cast<ErrorCode>(error), hidl_vec<uint8_t>());
		return Void();
	}
	append32(req, kCmdUpgrade);
	append32(req, 20);
	append32(req, static_cast<uint32_t>(keyBlobToUpgrade.size()));
	append32(req, static_cast<uint32_t>(20 + keyBlobToUpgrade.size()));
	append32(req, serialized.count);
	appendBytes(req, keyBlobToUpgrade.data(), keyBlobToUpgrade.size());
	appendSerialized(req, serialized);
	if (send(req, &rsp)) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, hidl_vec<uint8_t>());
		return Void();
	}
	int32_t status = static_cast<int32_t>(rd32(rsp.data()));

	if (status != 0) {
		_hidl_cb(static_cast<ErrorCode>(status), hidl_vec<uint8_t>());
		return Void();
	}
	uint32_t offset = rd32(rsp.data() + 8);
	uint32_t len = rd32(rsp.data() + 12);

	if (offset + len > rsp.size()) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, hidl_vec<uint8_t>());
		return Void();
	}
	_hidl_cb(ErrorCode::OK,
		 toHidlVec(std::vector<uint8_t>(rsp.begin() + offset, rsp.begin() + offset + len)));
	return Void();
}

Return<ErrorCode> KeymasterDevice::deleteKey(const hidl_vec<uint8_t>& keyBlob)
{
	std::vector<uint8_t> req, rsp;

	append32(req, kCmdDelete);
	append32(req, 12);
	append32(req, static_cast<uint32_t>(keyBlob.size()));
	appendBytes(req, keyBlob.data(), keyBlob.size());
	if (send(req, &rsp))
		return ErrorCode::UNKNOWN_ERROR;
	return static_cast<ErrorCode>(static_cast<int32_t>(rd32(rsp.data())));
}

Return<ErrorCode> KeymasterDevice::deleteAllKeys()
{
	std::vector<uint8_t> req, rsp;

	append32(req, kCmdDeleteAll);
	if (send(req, &rsp))
		return ErrorCode::UNKNOWN_ERROR;
	return static_cast<ErrorCode>(static_cast<int32_t>(rd32(rsp.data())));
}

Return<ErrorCode> KeymasterDevice::destroyAttestationIds()
{
	std::vector<uint8_t> req, rsp;

	append32(req, kCmdDestroyIds);
	append32(req, 0);
	if (send(req, &rsp))
		return ErrorCode::UNKNOWN_ERROR;
	return static_cast<ErrorCode>(static_cast<int32_t>(rd32(rsp.data())));
}

Return<void> KeymasterDevice::begin(KeyPurpose purpose, const hidl_vec<uint8_t>& keyBlob,
				    const hidl_vec<KeyParameter>& inParams,
				    const HardwareAuthToken& authToken, begin_cb _hidl_cb)
{
	std::vector<KeyParameter> params(inParams.begin(), inParams.end());
	std::vector<uint8_t> req, rsp;
	SerializedParams serialized;
	int32_t error = 0;

	appendAuthTokenParam(params, authToken);
	if (!serializeParams(params, &serialized, &error)) {
		_hidl_cb(static_cast<ErrorCode>(error), hidl_vec<KeyParameter>(), 0);
		return Void();
	}
	append32(req, kCmdBegin);
	append32(req, static_cast<uint32_t>(purpose));
	append32(req, 24);
	append32(req, static_cast<uint32_t>(keyBlob.size()));
	append32(req, static_cast<uint32_t>(24 + keyBlob.size()));
	append32(req, serialized.count);
	appendBytes(req, keyBlob.data(), keyBlob.size());
	appendSerialized(req, serialized);
	if (send(req, &rsp)) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, hidl_vec<KeyParameter>(), 0);
		return Void();
	}
	int32_t status = static_cast<int32_t>(rd32(rsp.data()));

	if (status != 0) {
		_hidl_cb(static_cast<ErrorCode>(status), hidl_vec<KeyParameter>(), 0);
		return Void();
	}
	uint64_t handle = rd64(rsp.data() + 8);
	uint32_t algorithm = rd32(rsp.data() + 16);
	uint32_t nonce_len = rd32(rsp.data() + 36);
	std::vector<KeyParameter> out_params;

	if (nonce_len > 0) {
		if (nonce_len > 16)
			nonce_len = 16;
		out_params.push_back(makeBytes(kTagNonce, rsp.data() + 20, nonce_len));
	}
	{
		std::lock_guard<std::mutex> lock(mutex_);

		operations_[handle] = {static_cast<uint32_t>(purpose), algorithm};
	}
	_hidl_cb(ErrorCode::OK, toHidlVec(out_params), handle);
	return Void();
}

Return<void> KeymasterDevice::update(uint64_t operationHandle,
				     const hidl_vec<KeyParameter>& inParams,
				     const hidl_vec<uint8_t>& input,
				     const HardwareAuthToken& authToken, const VerificationToken&,
				     update_cb _hidl_cb)
{
	std::vector<KeyParameter> params(inParams.begin(), inParams.end());
	std::vector<uint8_t> req, rsp;
	SerializedParams serialized;
	int32_t error = 0;

	appendAuthTokenParam(params, authToken);
	if (!serializeParams(params, &serialized, &error)) {
		_hidl_cb(static_cast<ErrorCode>(error), 0, hidl_vec<KeyParameter>(),
			 hidl_vec<uint8_t>());
		return Void();
	}
	size_t input_len = std::min<size_t>(input.size(), kUpdateInputCap);

	append32(req, kCmdUpdate);
	append64(req, operationHandle);
	append32(req, 28);
	append32(req, serialized.count);
	append32(req, static_cast<uint32_t>(28 + serialized.table.size() +
					    serialized.blobs.size()));
	append32(req, static_cast<uint32_t>(input_len));
	appendSerialized(req, serialized);
	if (input_len)
		appendBytes(req, input.data(), input_len);
	if (send(req, &rsp)) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, 0, hidl_vec<KeyParameter>(),
			 hidl_vec<uint8_t>());
		return Void();
	}
	int32_t status = static_cast<int32_t>(rd32(rsp.data()));

	if (status != 0) {
		_hidl_cb(static_cast<ErrorCode>(status), 0, hidl_vec<KeyParameter>(),
			 hidl_vec<uint8_t>());
		return Void();
	}
	uint32_t out_off = rd32(rsp.data() + 8);
	uint32_t out_len = rd32(rsp.data() + 12);
	uint32_t consumed = rd32(rsp.data() + 16);
	hidl_vec<uint8_t> output;

	if (out_len && out_off + out_len <= rsp.size())
		output = toHidlVec(std::vector<uint8_t>(rsp.begin() + out_off,
						       rsp.begin() + out_off + out_len));
	_hidl_cb(ErrorCode::OK, consumed, hidl_vec<KeyParameter>(), output);
	return Void();
}

Return<void> KeymasterDevice::finish(uint64_t operationHandle,
				     const hidl_vec<KeyParameter>& inParams,
				     const hidl_vec<uint8_t>& input,
				     const hidl_vec<uint8_t>& signature,
				     const HardwareAuthToken& authToken, const VerificationToken&,
				     finish_cb _hidl_cb)
{
	std::vector<KeyParameter> params(inParams.begin(), inParams.end());
	std::vector<uint8_t> req, rsp;
	SerializedParams serialized;
	int32_t error = 0;
	std::vector<uint8_t> sig_bytes(signature.begin(), signature.end());
	Operation op = {0, 0};
	bool have_op = false;

	{
		std::lock_guard<std::mutex> lock(mutex_);
		auto it = operations_.find(operationHandle);

		if (it != operations_.end()) {
			op = it->second;
			have_op = true;
		}
	}
	if (have_op && op.purpose == 3 && op.algorithm == 3 && !sig_bytes.empty()) {
		std::vector<uint8_t> r, s;

		if (!derSigToRs(sig_bytes.data(), sig_bytes.size(), &r, &s)) {
			_hidl_cb(ErrorCode::VERIFICATION_FAILED, hidl_vec<KeyParameter>(),
				 hidl_vec<uint8_t>());
			return Void();
		}
		std::vector<uint8_t> transformed;

		transformed.resize(16);
		wr32(transformed.data() + 0, 16);
		wr32(transformed.data() + 4, static_cast<uint32_t>(r.size()));
		wr32(transformed.data() + 8, static_cast<uint32_t>(16 + r.size()));
		wr32(transformed.data() + 12, static_cast<uint32_t>(s.size()));
		appendBytes(transformed, r.data(), r.size());
		appendBytes(transformed, s.data(), s.size());
		sig_bytes = transformed;
	}

	appendAuthTokenParam(params, authToken);
	if (!serializeParams(params, &serialized, &error)) {
		_hidl_cb(static_cast<ErrorCode>(error), hidl_vec<KeyParameter>(),
			 hidl_vec<uint8_t>());
		return Void();
	}
	size_t input_len = std::min<size_t>(input.size(), kUpdateInputCap);

	append32(req, kCmdFinish);
	append64(req, operationHandle);
	append32(req, 36);
	append32(req, serialized.count);
	append32(req, static_cast<uint32_t>(36 + serialized.table.size() +
					    serialized.blobs.size()));
	append32(req, static_cast<uint32_t>(input_len));
	append32(req, sig_bytes.empty() ? 0 :
			    static_cast<uint32_t>(36 + serialized.table.size() +
						  serialized.blobs.size() + input_len));
	append32(req, static_cast<uint32_t>(sig_bytes.size()));
	appendSerialized(req, serialized);
	if (input_len)
		appendBytes(req, input.data(), input_len);
	if (!sig_bytes.empty())
		appendBytes(req, sig_bytes.data(), sig_bytes.size());
	if (send(req, &rsp)) {
		_hidl_cb(ErrorCode::UNKNOWN_ERROR, hidl_vec<KeyParameter>(),
			 hidl_vec<uint8_t>());
		return Void();
	}
	int32_t status = static_cast<int32_t>(rd32(rsp.data()));

	{
		std::lock_guard<std::mutex> lock(mutex_);

		operations_.erase(operationHandle);
	}
	if (status != 0) {
		_hidl_cb(static_cast<ErrorCode>(status), hidl_vec<KeyParameter>(),
			 hidl_vec<uint8_t>());
		return Void();
	}
	uint32_t out_off = rd32(rsp.data() + 8);
	uint32_t out_len = rd32(rsp.data() + 12);
	std::vector<uint8_t> output;

	if (out_len && out_off + out_len <= rsp.size())
		output.assign(rsp.begin() + out_off, rsp.begin() + out_off + out_len);
	if (have_op && op.purpose == 2 && op.algorithm == 3 && !output.empty()) {
		std::vector<uint8_t> der;

		if (!rawSigToDer(output.data(), output.size(), &der)) {
			_hidl_cb(ErrorCode::UNKNOWN_ERROR, hidl_vec<KeyParameter>(),
				 hidl_vec<uint8_t>());
			return Void();
		}
		output = der;
	}
	_hidl_cb(ErrorCode::OK, hidl_vec<KeyParameter>(), toHidlVec(output));
	return Void();
}

Return<ErrorCode> KeymasterDevice::abort(uint64_t operationHandle)
{
	std::vector<uint8_t> req, rsp;

	append32(req, kCmdAbort);
	append64(req, operationHandle);
	if (send(req, &rsp))
		return ErrorCode::UNKNOWN_ERROR;
	{
		std::lock_guard<std::mutex> lock(mutex_);

		operations_.erase(operationHandle);
	}
	return static_cast<ErrorCode>(static_cast<int32_t>(rd32(rsp.data())));
}

}  // namespace keymaster
}  // namespace strayloaf
