// SPDX-License-Identifier: GPL-3.0-or-later
// NMEA 0183 语句的校验与解析实现。
#include "Nmea.h"

#include <aidl/android/hardware/gnss/GnssLocation.h>

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

namespace aidl::android::hardware::gnss::dby {

namespace {

using ::aidl::android::hardware::gnss::GnssLocation;

std::vector<std::string_view> SplitFields(std::string_view body) {
    std::vector<std::string_view> fields;
    size_t start = 0;
    for (size_t i = 0; i <= body.size(); ++i) {
        if (i == body.size() || body[i] == ',') {
            fields.push_back(body.substr(start, i - start));
            start = i + 1;
        }
    }
    return fields;
}

std::optional<int> ParseInt(std::string_view text) {
    if (text.empty()) return std::nullopt;
    std::string value(text);
    char* end = nullptr;
    long parsed = std::strtol(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != '\0') return std::nullopt;
    return static_cast<int>(parsed);
}

std::optional<double> ParseDouble(std::string_view text) {
    if (text.empty()) return std::nullopt;
    std::string value(text);
    char* end = nullptr;
    double parsed = std::strtod(value.c_str(), &end);
    if (end == value.c_str() || *end != '\0' || !std::isfinite(parsed)) return std::nullopt;
    return parsed;
}

std::string_view Field(const std::vector<std::string_view>& fields, size_t index) {
    return index < fields.size() ? fields[index] : std::string_view();
}

double NmeaCoordinate(std::string_view value, std::string_view hemisphere) {
    auto raw = ParseDouble(value);
    if (!raw) return 0.0;
    int degrees = static_cast<int>(*raw / 100.0);
    double minutes = *raw - degrees * 100.0;
    double result = degrees + minutes / 60.0;
    if (!hemisphere.empty() && (hemisphere[0] == 'S' || hemisphere[0] == 'W')) result = -result;
    return result;
}

bool ParseHms(std::string_view text, int* hour, int* minute, double* second) {
    auto raw = ParseDouble(text);
    if (!raw || *raw < 0.0) return false;
    int total = static_cast<int>(*raw / 100.0);
    *hour = total / 100;
    *minute = total % 100;
    *second = *raw - static_cast<double>(total) * 100.0;
    if (*hour < 0 || *hour > 23 || *minute < 0 || *minute > 59 || *second < 0.0 ||
        *second >= 60.0)
        return false;
    return true;
}

bool ParseDate(std::string_view text, bool four_digit_year, int* year, int* month, int* day) {
    if (text.size() != (four_digit_year ? 8u : 6u)) return false;
    for (char c : text) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    }
    int d = 0, m = 0, y = 0;
    std::sscanf(std::string(text).c_str(), four_digit_year ? "%2d%2d%4d" : "%2d%2d%2d", &d, &m,
                &y);
    if (!four_digit_year) y += y >= 80 ? 1900 : 2000;
    if (d < 1 || d > 31 || m < 1 || m > 12 || y < 1980 || y > 2199) return false;
    *year = y;
    *month = m;
    *day = d;
    return true;
}

int64_t ToUtcMillis(std::string_view date, std::string_view time_hm, bool four_digit_year) {
    int year = 0, month = 0, day = 0;
    int hour = 0, minute = 0;
    double second = 0.0;
    if (!ParseDate(date, four_digit_year, &year, &month, &day)) return 0;
    if (!ParseHms(time_hm, &hour, &minute, &second)) return 0;

    struct tm tm {};
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = static_cast<int>(second);
    time_t seconds = timegm(&tm);
    if (seconds == static_cast<time_t>(-1)) return 0;

    int64_t millis = static_cast<int64_t>(seconds) * 1000;
    millis += static_cast<int64_t>(std::llround((second - std::floor(second)) * 1000.0));
    return millis;
}

GnssConstellationType ConstellationFromTalker(std::string_view talker) {
    if (talker.size() != 2 || talker[0] != 'G') return GnssConstellationType::UNKNOWN;
    switch (talker[1]) {
        case 'P':
            return GnssConstellationType::GPS;
        case 'L':
            return GnssConstellationType::GLONASS;
        case 'A':
            return GnssConstellationType::GALILEO;
        case 'B':
            return GnssConstellationType::BEIDOU;
        case 'Q':
            return GnssConstellationType::QZSS;
        default:
            return GnssConstellationType::UNKNOWN;
    }
}

GnssConstellationType ConstellationFromSystemId(int system_id) {
    switch (system_id) {
        case 1:
            return GnssConstellationType::GPS;
        case 2:
            return GnssConstellationType::GLONASS;
        case 3:
            return GnssConstellationType::GALILEO;
        case 4:
            return GnssConstellationType::BEIDOU;
        case 5:
            return GnssConstellationType::QZSS;
        case 6:
            return GnssConstellationType::IRNSS;
        default:
            return GnssConstellationType::UNKNOWN;
    }
}

unsigned char HexValue(char c) {
    if (c >= '0' && c <= '9') return static_cast<unsigned char>(c - '0');
    if (c >= 'A' && c <= 'F') return static_cast<unsigned char>(c - 'A' + 10);
    if (c >= 'a' && c <= 'f') return static_cast<unsigned char>(c - 'a' + 10);
    return 0xff;
}

}  // namespace

bool VerifyNmeaChecksum(std::string_view line) {
    if (line.size() < 6 || line.front() != '$') return false;
    if (line.back() == '\r' || line.back() == '\n') return false;
    size_t star = line.rfind('*');
    if (star == std::string_view::npos || star + 3 != line.size() || star < 2) return false;
    unsigned char high = HexValue(line[star + 1]);
    unsigned char low = HexValue(line[star + 2]);
    if (high == 0xff || low == 0xff) return false;
    unsigned char checksum = 0;
    for (size_t i = 1; i < star; ++i) {
        unsigned char c = static_cast<unsigned char>(line[i]);
        if (c < 0x20 || c > 0x7e) return false;
        checksum ^= c;
    }
    return checksum == static_cast<unsigned char>((high << 4) | low);
}

std::string MakeNmeaSentence(std::string_view body) {
    unsigned char checksum = 0;
    for (unsigned char c : body) checksum ^= c;
    char suffix[6];
    std::snprintf(suffix, sizeof(suffix), "*%02X\r\n", checksum);
    std::string sentence;
    sentence.reserve(body.size() + 7);
    sentence.push_back('$');
    sentence.append(body);
    sentence.append(suffix);
    return sentence;
}

bool IsStandardNmea(std::string_view line) {
    if (line.size() < 9 || line[0] != '$' || line[1] != 'G') return false;
    for (size_t i = 2; i < 6; ++i) {
        char c = line[i];
        if (c < 'A' || c > 'Z') return false;
    }
    return true;
}

void NmeaParser::Reset() {
    gga_.reset();
    rmc_.reset();
    vdop_ = 0.0;
    has_vdop_ = false;
    satellites_.clear();
    used_.clear();
    saw_gsv_ = false;
    last_date_.clear();
}

void NmeaParser::ParseGga(const std::vector<std::string_view>& fields) {
    Gga gga;
    gga.time = std::string(Field(fields, 1));

    auto latitude_raw = ParseDouble(Field(fields, 2));
    auto longitude_raw = ParseDouble(Field(fields, 4));
    if (latitude_raw && longitude_raw) {
        gga.latitude = NmeaCoordinate(Field(fields, 2), Field(fields, 3));
        gga.longitude = NmeaCoordinate(Field(fields, 4), Field(fields, 5));
        gga.has_lat_lon = true;
    }
    gga.quality = ParseInt(Field(fields, 6)).value_or(0);
    if (auto hdop = ParseDouble(Field(fields, 8))) {
        gga.hdop = *hdop;
        gga.has_hdop = *hdop > 0.0;
    }
    if (auto altitude = ParseDouble(Field(fields, 9))) {
        gga.altitude = *altitude;
        gga.has_altitude = true;
    }
    gga_ = gga;
}

void NmeaParser::ParseRmc(const std::vector<std::string_view>& fields) {
    Rmc rmc;
    rmc.time = std::string(Field(fields, 1));
    auto status = Field(fields, 2);
    rmc.active = !status.empty() && status[0] == 'A';

    auto latitude_raw = ParseDouble(Field(fields, 3));
    auto longitude_raw = ParseDouble(Field(fields, 5));
    if (latitude_raw && longitude_raw) {
        rmc.latitude = NmeaCoordinate(Field(fields, 3), Field(fields, 4));
        rmc.longitude = NmeaCoordinate(Field(fields, 5), Field(fields, 6));
        rmc.has_lat_lon = true;
    }
    if (auto speed = ParseDouble(Field(fields, 7))) {
        rmc.speed_mps = *speed * 0.514444;
        rmc.has_speed = true;
    }
    if (auto course = ParseDouble(Field(fields, 8))) {
        rmc.course = *course;
        rmc.has_course = true;
    }
    rmc.date = std::string(Field(fields, 9));
    if (!rmc.date.empty()) last_date_ = rmc.date;
    rmc_ = rmc;
}

void NmeaParser::ParseGsa(const std::vector<std::string_view>& fields) {
    std::string_view header = Field(fields, 0);
    GnssConstellationType constellation =
            ConstellationFromTalker(header.size() >= 2 ? header.substr(0, 2) : std::string_view());

    if (fields.size() >= 19) {
        auto system_id = ParseInt(Field(fields, 18));
        if (system_id) {
            auto mapped = ConstellationFromSystemId(*system_id);
            if (mapped != GnssConstellationType::UNKNOWN) constellation = mapped;
        }
    }
    if (fields.size() >= 18) {
        if (auto vdop = ParseDouble(Field(fields, 17))) {
            if (*vdop > 0.0) {
                vdop_ = *vdop;
                has_vdop_ = true;
            }
        }
    }
    if (constellation == GnssConstellationType::UNKNOWN) return;

    for (size_t i = 3; i <= 14 && i < fields.size(); ++i) {
        auto svid = ParseInt(fields[i]);
        if (svid && *svid > 0) {
            used_.emplace(static_cast<int>(constellation), *svid);
        }
    }
}

void NmeaParser::ParseGsv(const std::vector<std::string_view>& fields) {
    std::string_view header = Field(fields, 0);
    GnssConstellationType constellation =
            ConstellationFromTalker(header.size() >= 2 ? header.substr(0, 2) : std::string_view());
    if (constellation == GnssConstellationType::UNKNOWN) return;

    saw_gsv_ = true;
    int total_svs = ParseInt(Field(fields, 3)).value_or(0);
    if (total_svs <= 0) return;

    size_t end = fields.size();
    if (end >= 4 && (end - 4) % 4 == 1) end--;
    for (size_t i = 4; i + 3 < end; i += 4) {
        auto svid = ParseInt(fields[i]);
        if (!svid || *svid <= 0) continue;
        ParsedSatellite satellite;
        satellite.svid = *svid;
        satellite.constellation = constellation;
        satellite.elevation_degrees = static_cast<float>(ParseDouble(fields[i + 1]).value_or(0.0));
        satellite.azimuth_degrees = static_cast<float>(ParseDouble(fields[i + 2]).value_or(0.0));
        satellite.cn0_db_hz = static_cast<float>(ParseDouble(fields[i + 3]).value_or(0.0));
        satellites_[{static_cast<int>(constellation), *svid}] = satellite;
    }
}

void NmeaParser::ParseZda(const std::vector<std::string_view>& fields) {
    auto day = ParseInt(Field(fields, 2));
    auto month = ParseInt(Field(fields, 3));
    auto year = ParseInt(Field(fields, 4));
    if (day && month && year && *month >= 1 && *month <= 12 && *day >= 1 && *day <= 31 &&
        *year >= 1980) {
        char buffer[16];
        std::snprintf(buffer, sizeof(buffer), "%02d%02d%04d", *day, *month, *year);
        last_date_ = buffer;
    }
}

NmeaParser::Event NmeaParser::Parse(const std::string& sentence, ParsedLocation* location,
                                    std::vector<ParsedSatellite>* satellites) {
    size_t star = sentence.rfind('*');
    if (star == std::string::npos || star < 2) return Event::kNone;
    std::string_view body(sentence.data() + 1, star - 1);
    std::vector<std::string_view> fields = SplitFields(body);
    if (fields.empty() || fields[0].size() < 5) return Event::kNone;

    std::string_view header = fields[0];
    std::string_view type = header.substr(2);
    if (type == "GGA") {
        ParseGga(fields);
    } else if (type == "RMC") {
        ParseRmc(fields);
        if (!rmc_ || !rmc_->active) return Event::kNone;
        bool have_gga =
                gga_ && gga_->quality > 0 && gga_->has_lat_lon && gga_->time == rmc_->time;
        if (!have_gga && !rmc_->has_lat_lon) return Event::kNone;

        ParsedLocation parsed;
        parsed.gnss_location_flags = GnssLocation::HAS_LAT_LONG;
        if (have_gga) {
            parsed.latitude_degrees = gga_->latitude;
            parsed.longitude_degrees = gga_->longitude;
        } else {
            parsed.latitude_degrees = rmc_->latitude;
            parsed.longitude_degrees = rmc_->longitude;
        }
        if (have_gga && gga_->has_altitude) {
            parsed.altitude_meters = gga_->altitude;
            parsed.gnss_location_flags |= GnssLocation::HAS_ALTITUDE;
        }
        if (rmc_->has_speed) {
            parsed.speed_meters_per_sec = rmc_->speed_mps;
            parsed.gnss_location_flags |= GnssLocation::HAS_SPEED;
        }
        if (rmc_->has_course) {
            parsed.bearing_degrees = rmc_->course;
            parsed.gnss_location_flags |= GnssLocation::HAS_BEARING;
        }
        if (have_gga && gga_->has_hdop) {
            parsed.horizontal_accuracy_meters = gga_->hdop * 5.0;
            parsed.gnss_location_flags |= GnssLocation::HAS_HORIZONTAL_ACCURACY;
            double vdop = has_vdop_ ? vdop_ : gga_->hdop * 1.5;
            parsed.vertical_accuracy_meters = vdop * 5.0;
            parsed.gnss_location_flags |= GnssLocation::HAS_VERTICAL_ACCURACY;
        }
        parsed.timestamp_millis = ToUtcMillis(rmc_->date, rmc_->time, false);
        if (parsed.timestamp_millis == 0 && !last_date_.empty()) {
            parsed.timestamp_millis = ToUtcMillis(last_date_, rmc_->time, false);
        }
        if (location) *location = parsed;
        return Event::kLocation;
    } else if (type == "GSA") {
        ParseGsa(fields);
    } else if (type == "GSV") {
        ParseGsv(fields);
    } else if (type == "ZDA") {
        ParseZda(fields);
        if (saw_gsv_ && satellites) {
            satellites->clear();
            satellites->reserve(satellites_.size());
            for (const auto& [key, satellite] : satellites_) {
                ParsedSatellite item = satellite;
                item.used_in_fix = used_.count(key) > 0;
                satellites->push_back(item);
            }
        }
        bool report = saw_gsv_;
        satellites_.clear();
        used_.clear();
        saw_gsv_ = false;
        has_vdop_ = false;
        vdop_ = 0.0;
        if (report) return Event::kSatellites;
    }
    return Event::kNone;
}

}  // namespace aidl::android::hardware::gnss::dby
