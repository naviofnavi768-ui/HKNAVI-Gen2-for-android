#include "gps_bridge.h"
#include <android/log.h>
#include <cmath>
#include <cstdio>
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

    nmea_buffer_ = generateNMEA();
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
