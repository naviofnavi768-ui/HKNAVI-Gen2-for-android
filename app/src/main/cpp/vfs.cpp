#include "vfs.h"
#include <android/log.h>
#include <algorithm>

#define TAG "VFS"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

VirtualFS::VirtualFS() {}

void VirtualFS::setRoot(const std::string& android_path) {
    root_ = android_path;
}

void VirtualFS::addMount(const std::string& wince_path, const std::string& android_path) {
    mounts_[normalizePath(wince_path)] = android_path;
    LOGI("Mount: %s -> %s", wince_path.c_str(), android_path.c_str());
}

std::string VirtualFS::normalizePath(const std::string& path) {
    std::string result = path;
    std::replace(result.begin(), result.end(), '\\', '/');
    // Remove leading slash for comparison
    if (!result.empty() && result[0] == '/') result = result.substr(1);
    // Lowercase for case-insensitive matching
    std::transform(result.begin(), result.end(), result.begin(), ::tolower);
    return result;
}

std::string VirtualFS::resolve(const std::string& wince_path) {
    std::string norm = normalizePath(wince_path);
    LOGI("Resolve: %s -> norm: %s", wince_path.c_str(), norm.c_str());

    // Check mounts (longest prefix match)
    std::string best_mount;
    std::string best_target;
    for (auto& [mount, target] : mounts_) {
        if (norm.find(mount) == 0 && mount.length() > best_mount.length()) {
            best_mount = mount;
            best_target = target;
        }
    }

    if (!best_mount.empty()) {
        std::string remainder = norm.substr(best_mount.length());
        if (!remainder.empty() && remainder[0] == '/') remainder = remainder.substr(1);
        std::string result = best_target + "/" + remainder;
        LOGI("  -> %s", result.c_str());
        return result;
    }

    // Default: map to root
    std::string result = root_ + "/" + norm;
    LOGI("  -> (default) %s", result.c_str());
    return result;
}

int VirtualFS::openFile(const std::string& real_path, uint32_t access, uint32_t disposition) {
    int flags = 0;

    // GENERIC_READ = 0x80000000, GENERIC_WRITE = 0x40000000
    if ((access & 0x80000000) && (access & 0x40000000)) flags = O_RDWR;
    else if (access & 0x40000000) flags = O_WRONLY;
    else flags = O_RDONLY;

    // CREATE_ALWAYS=2, OPEN_EXISTING=3, OPEN_ALWAYS=4, CREATE_NEW=1
    switch (disposition) {
        case 1: flags |= O_CREAT | O_EXCL; break;
        case 2: flags |= O_CREAT | O_TRUNC; break;
        case 4: flags |= O_CREAT; break;
        default: break;
    }

    int fd = open(real_path.c_str(), flags, 0666);
    LOGI("openFile: %s -> fd=%d", real_path.c_str(), fd);
    return fd;
}

uint32_t VirtualFS::getAttributes(const std::string& real_path) {
    struct stat st;
    if (stat(real_path.c_str(), &st) != 0) return 0xFFFFFFFF;
    uint32_t attrs = 0;
    if (S_ISDIR(st.st_mode)) attrs |= 0x10; // FILE_ATTRIBUTE_DIRECTORY
    if (!(st.st_mode & S_IWUSR)) attrs |= 0x01; // FILE_ATTRIBUTE_READONLY
    if (attrs == 0) attrs = 0x80; // FILE_ATTRIBUTE_NORMAL
    return attrs;
}
