#pragma once
#include <string>
#include <unordered_map>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

class VirtualFS {
public:
    VirtualFS();
    void setRoot(const std::string& android_path);
    void addMount(const std::string& wince_path, const std::string& android_path);
    std::string resolve(const std::string& wince_path);
    int openFile(const std::string& real_path, uint32_t access, uint32_t disposition);
    uint32_t getAttributes(const std::string& real_path);

private:
    std::string root_;
    std::unordered_map<std::string, std::string> mounts_;
    std::string normalizePath(const std::string& path);
};
