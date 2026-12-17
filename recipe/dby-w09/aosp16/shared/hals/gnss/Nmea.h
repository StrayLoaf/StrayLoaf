// SPDX-License-Identifier: GPL-3.0-or-later
// NMEA 0183 语句的校验与解析：把 AG3335 输出的 GGA、RMC、GSA、GSV 与 ZDA
// 转换成 AIDL 层可以直接使用的位置与卫星状态。
#pragma once

#include <aidl/android/hardware/gnss/GnssConstellationType.h>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aidl::android::hardware::gnss::dby {

using ::aidl::android::hardware::gnss::GnssConstellationType;

struct ParsedLocation {
    int gnss_location_flags = 0;
    double latitude_degrees = 0.0;
    double longitude_degrees = 0.0;
    double altitude_meters = 0.0;
    double speed_meters_per_sec = 0.0;
    double bearing_degrees = 0.0;
    double horizontal_accuracy_meters = 0.0;
    double vertical_accuracy_meters = 0.0;
    int64_t timestamp_millis = 0;
};

struct ParsedSatellite {
    int svid = 0;
    GnssConstellationType constellation = GnssConstellationType::UNKNOWN;
    float cn0_db_hz = 0.0f;
    float elevation_degrees = 0.0f;
    float azimuth_degrees = 0.0f;
    bool used_in_fix = false;
};

// 校验不带 CRLF 的完整语句（$ 开头，*HH 结尾）。
bool VerifyNmeaChecksum(std::string_view line);

// 给正文补上 $、*HH 与 CRLF；正文不含 $ 与 *。
std::string MakeNmeaSentence(std::string_view body);

// 只保留 GNSS 的标准 NMEA 语句（$GP、$GL、$GA、$GB、$GQ、$GN 等 G 开头的话者）。
bool IsStandardNmea(std::string_view line);

class NmeaParser {
  public:
    enum class Event {
        kNone,
        kLocation,
        kSatellites,
    };

    // 输入一条已校验的 NMEA 语句；位置在 RMC 与同秒的 GGA 配对完成后给出，
    // 卫星列表在每个历元的 ZDA 到达时汇总一次。
    Event Parse(const std::string& sentence, ParsedLocation* location,
                std::vector<ParsedSatellite>* satellites);

    void Reset();

  private:
    struct Gga {
        std::string time;
        double latitude = 0.0;
        double longitude = 0.0;
        double altitude = 0.0;
        double hdop = 0.0;
        int quality = 0;
        bool has_lat_lon = false;
        bool has_altitude = false;
        bool has_hdop = false;
    };

    struct Rmc {
        std::string time;
        std::string date;
        double latitude = 0.0;
        double longitude = 0.0;
        double speed_mps = 0.0;
        double course = 0.0;
        bool active = false;
        bool has_lat_lon = false;
        bool has_speed = false;
        bool has_course = false;
    };

    void ParseGga(const std::vector<std::string_view>& fields);
    void ParseRmc(const std::vector<std::string_view>& fields);
    void ParseGsa(const std::vector<std::string_view>& fields);
    void ParseGsv(const std::vector<std::string_view>& fields);
    void ParseZda(const std::vector<std::string_view>& fields);

    std::optional<Gga> gga_;
    std::optional<Rmc> rmc_;
    double vdop_ = 0.0;
    bool has_vdop_ = false;

    // 一个历元内的卫星信息，ZDA 上报后清空，供下一秒的 GSV 重新填充。
    std::map<std::pair<int, int>, ParsedSatellite> satellites_;
    std::set<std::pair<int, int>> used_;
    bool saw_gsv_ = false;
    std::string last_date_;
};

}  // namespace aidl::android::hardware::gnss::dby
