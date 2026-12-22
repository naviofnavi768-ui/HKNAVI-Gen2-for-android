#include "gps_bridge.h"
#include <android/log.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#define TAG "GpsBridge"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

GpsBridge::GpsBridge() {}

uint32_t GpsBridge::openPort(const std::string& port) {
    LOGI("GPS port opened: %s", port.c_str());
    port_open_ = true;
    return GPS_HANDLE;
}

bool GpsBridge::isGpsHandle(uint32_t handle) {
    return handle == GPS_HANDLE && port_open_;
}

void GpsBridge::updateLocation(double lat, double lon, double alt,
                               float speed, float bearing, float accuracy,
                               int satellites, bool fix) {
    std::lock_guard<std::mutex> lock(mutex_);
    lat_ = lat;
    lon_ = lon;
    alt_ = alt;
    speed_ = speed;
    bearing_ = bearing;
    accuracy_ = accuracy;
    satellites_ = satellites;
    has_fix_ = fix;
    fix_time_ = Clock::now();

    nmea_buffer_ = generateNMEA();
}

uint32_t GpsBridge::sensorPacket(uint8_t* buffer, uint32_t size) {
    using namespace std::chrono;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = Clock::now();
    const double dt = packets_ ? duration<double>(now - last_packet_).count() : 0.2;
    if (!has_fix_ || size < kSensorPacketSize || dt < 0.2) return 0;

    // Android reports once a second. Continue along the last heading in between, but not for long.
    const double age = duration<double>(now - fix_time_).count();
    const bool valid = age < 10;
    const double speed = valid && speed_ >= 0.5f ? speed_ : 0; // m/s; slower is noise
    const double ahead = speed * std::min(age, 1.5);
    double heading = heading_, turn = 0;
    if (speed > 0) {
        // The program measures angles counterclockwise from east. Meaningless while standing still.
        heading = std::fmod(450.0 - bearing_, 360.0);
        turn = packets_ ? std::remainder(heading - heading_, 360.0) : 0;
    }
    constexpr double kRad = M_PI / 180, kMetresPerDegree = 111320;
    const double lat = lat_ + ahead * sin(heading * kRad) / kMetresPerDegree;
    const double lon = lon_ + ahead * cos(heading * kRad) / (kMetresPerDegree * cos(lat_ * kRad));
    const int32_t x = (int32_t)llround(lon * 3600000), y = (int32_t)llround(lat * 3600000); // 1/1000 arc second

    memset(buffer, 0, kSensorPacketSize);
    uint8_t* s = buffer + 8;
    auto i32 = [&](uint8_t* p, int32_t v) { memcpy(p, &v, 4); };
    auto f64 = [&](uint32_t at, double v) { memcpy(s + at, &v, 8); };
    auto u16 = [&](uint32_t at, uint16_t v) { memcpy(s + at, &v, 2); };
    i32(buffer, 0x3E9);
    // As received from the satellites. The names of 0x34, 0x48, 0x58 and 0x60 are guesses.
    s[0x34] = valid;
    i32(s + 0x38, (int32_t)duration_cast<milliseconds>(now.time_since_epoch()).count());
    i32(s + 0x3C, x);
    i32(s + 0x40, y);
    f64(0x48, alt_);
    f64(0x50, speed);
    i32(s + 0x58, satellites_);
    f64(0x60, heading);
    const time_t t = time(nullptr);
    struct tm utc;
    gmtime_r(&t, &utc); // the program adds 9 hours and fills in the 12-hour clock
    i32(s + 0x68, utc.tm_year + 1900);
    i32(s + 0x6C, utc.tm_mon + 1);
    i32(s + 0x70, utc.tm_mday);
    i32(s + 0x7C, utc.tm_hour);
    i32(s + 0x80, utc.tm_min);
    i32(s + 0x84, utc.tm_sec);
    const double dop = valid ? std::clamp(accuracy_ / 5.0, 1.0, 50.0) : 99.0;
    f64(0x88, dop);
    f64(0x90, dop);
    // Combined with the car's wheel and turn sensors: what map matching works on
    const uint16_t error = (uint16_t)std::clamp(accuracy_ * 10.0, 10.0, 1400.0); // 1415 and up is "unknown"
    i32(s + 0x9C, valid && accuracy_ < 100 ? 2 : 1); // 2: position can be trusted
    i32(s + 0xA0, x);
    i32(s + 0xA4, y);
    f64(0xA8, heading);
    u16(0xB0, error);
    u16(0xB2, error);
    f64(0xB8, speed);
    f64(0xC8, turn);
    f64(0xD0, 0.39); // metres per wheel pulse, the program's own default
    f64(0xD8, 0.39);
    i32(s + 0xF0, (int32_t)std::min(dt * 1000, 2000.0)); // ms covered by this packet
    f64(0xF8, speed * std::min(dt, 2.0)); // metres travelled in that time
    i32(s + 0x108, valid); // GPS symbol on the screen
    i32(s + 0x10C, 1);

    heading_ = heading;
    last_packet_ = now;
    if (packets_++ == 0) LOGI("First position packet sent");
    if (packets_ % 150 == 0) LOGI("Position packets: %u valid=%d accuracy=%.0f satellites=%d speed=%.1f", packets_, valid, accuracy_, satellites_, speed);
    return kSensorPacketSize;
}

uint32_t GpsBridge::read(uint8_t* buffer, uint32_t size) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (nmea_buffer_.empty()) {
        nmea_buffer_ = generateNMEA();
    }

    uint32_t to_copy = std::min(size, (uint32_t)nmea_buffer_.size());
    if (to_copy == 0) return 0;

    memcpy(buffer, nmea_buffer_.data(), to_copy);
    nmea_buffer_.erase(0, to_copy);
    return to_copy;
}

uint8_t GpsBridge::nmeaChecksum(const std::string& sentence) {
    uint8_t cs = 0;
    for (char c : sentence) {
        cs ^= (uint8_t)c;
    }
    return cs;
}

std::string GpsBridge::generateNMEA() {
    return generateGPRMC() + generateGPGGA();
}

std::string GpsBridge::generateGPRMC() {
    time_t t = time(nullptr);
    struct tm* utc = gmtime(&t);

    char time_str[16], date_str[16];
    snprintf(time_str, sizeof(time_str), "%02d%02d%02d.00",
             utc->tm_hour, utc->tm_min, utc->tm_sec);
    snprintf(date_str, sizeof(date_str), "%02d%02d%02d",
             utc->tm_mday, utc->tm_mon + 1, utc->tm_year % 100);

    // Convert decimal degrees to NMEA DDMM.MMMM format
    double abs_lat = fabs(lat_);
    int lat_deg = (int)abs_lat;
    double lat_min = (abs_lat - lat_deg) * 60.0;

    double abs_lon = fabs(lon_);
    int lon_deg = (int)abs_lon;
    double lon_min = (abs_lon - lon_deg) * 60.0;

    char lat_str[16], lon_str[16];
    snprintf(lat_str, sizeof(lat_str), "%02d%07.4f", lat_deg, lat_min);
    snprintf(lon_str, sizeof(lon_str), "%03d%07.4f", lon_deg, lon_min);

    // Speed in knots (m/s * 1.94384)
    float speed_knots = speed_ * 1.94384f;

    char body[256];
    snprintf(body, sizeof(body), "GPRMC,%s,%c,%s,%c,%s,%c,%.1f,%.1f,%s,,",
             time_str,
             has_fix_ ? 'A' : 'V',
             lat_str, lat_ >= 0 ? 'N' : 'S',
             lon_str, lon_ >= 0 ? 'E' : 'W',
             speed_knots, bearing_,
             date_str);

    uint8_t cs = nmeaChecksum(body);
    char sentence[300];
    snprintf(sentence, sizeof(sentence), "$%s*%02X\r\n", body, cs);
    return std::string(sentence);
}

std::string GpsBridge::generateGPGGA() {
    time_t t = time(nullptr);
    struct tm* utc = gmtime(&t);

    char time_str[16];
    snprintf(time_str, sizeof(time_str), "%02d%02d%02d.00",
             utc->tm_hour, utc->tm_min, utc->tm_sec);

    double abs_lat = fabs(lat_);
    int lat_deg = (int)abs_lat;
    double lat_min = (abs_lat - lat_deg) * 60.0;

    double abs_lon = fabs(lon_);
    int lon_deg = (int)abs_lon;
    double lon_min = (abs_lon - lon_deg) * 60.0;

    char lat_str[16], lon_str[16];
    snprintf(lat_str, sizeof(lat_str), "%02d%07.4f", lat_deg, lat_min);
    snprintf(lon_str, sizeof(lon_str), "%03d%07.4f", lon_deg, lon_min);

    // HDOP from accuracy (rough approximation)
    float hdop = accuracy_ > 0 ? accuracy_ / 5.0f : 99.9f;
    if (hdop > 99.9f) hdop = 99.9f;

    char body[256];
    snprintf(body, sizeof(body), "GPGGA,%s,%s,%c,%s,%c,%d,%02d,%.1f,%.1f,M,,M,,",
             time_str,
             lat_str, lat_ >= 0 ? 'N' : 'S',
             lon_str, lon_ >= 0 ? 'E' : 'W',
             has_fix_ ? 1 : 0,
             satellites_,
             hdop, alt_);

    uint8_t cs = nmeaChecksum(body);
    char sentence[300];
    snprintf(sentence, sizeof(sentence), "$%s*%02X\r\n", body, cs);
    return std::string(sentence);
}
