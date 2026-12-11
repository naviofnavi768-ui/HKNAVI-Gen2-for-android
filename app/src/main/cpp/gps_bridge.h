#pragma once
#include <cstdint>
#include <string>
#include <mutex>
#include <atomic>

static const uint32_t GPS_HANDLE = 0xA000;

class GpsBridge {
public:
    GpsBridge();

    uint32_t openPort(const std::string& port);
    bool isGpsHandle(uint32_t handle);
    uint32_t read(uint8_t* buffer, uint32_t size);

    // Called from Java via JNI when Android location updates
    void updateLocation(double lat, double lon, double alt,
                       float speed, float bearing, float accuracy,
                       int satellites, bool fix);

private:
    std::string generateNMEA();
    std::string generateGPRMC();
    std::string generateGPGGA();
    uint8_t nmeaChecksum(const std::string& sentence);

    std::mutex mutex_;
    std::atomic<bool> port_open_{false};
    std::string nmea_buffer_;

    double lat_ = 0, lon_ = 0, alt_ = 0;
    float speed_ = 0, bearing_ = 0, accuracy_ = 0;
    int satellites_ = 0;
    bool has_fix_ = false;
};
