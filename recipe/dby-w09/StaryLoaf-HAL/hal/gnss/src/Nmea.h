// SPDX-License-Identifier: GPL-3.0-or-later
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

namespace aidl::android::hardware::gnss::strayloaf {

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

bool VerifyNmeaChecksum(std::string_view line);

std::string MakeNmeaSentence(std::string_view body);

bool IsStandardNmea(std::string_view line);

class NmeaParser {
  public:
    enum class Event {
        kNone,
        kLocation,
        kSatellites,
    };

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

    std::map<std::pair<int, int>, ParsedSatellite> satellites_;
    std::set<std::pair<int, int>> used_;
    bool saw_gsv_ = false;
    std::string last_date_;
};

}
