#pragma once
#include "pe_loader.h"
#include <string>

// WinCE type definitions
typedef uint32_t HANDLE;
typedef uint32_t HWND;
typedef uint32_t HDC;
typedef uint32_t HMODULE;
typedef uint32_t BOOL;
typedef uint32_t DWORD;
typedef uint16_t WORD;
typedef uint8_t  BYTE;

static const uint32_t INVALID_HANDLE_VALUE = 0xFFFFFFFF;
static const uint32_t TRUE_VAL = 1;
static const uint32_t FALSE_VAL = 0;

class VirtualFS;
class GpsBridge;

class WinCEApi {
public:
    WinCEApi(PELoader& loader, VirtualFS& vfs, GpsBridge& gps);
    void registerAll();

private:
    void registerKernel();
    void registerFile();
    void registerGdi();
    void registerWindow();
    void registerComm();
    void registerMisc();

    PELoader& loader_;
    VirtualFS& vfs_;
    GpsBridge& gps_;

    uint32_t next_handle_;
    HANDLE allocHandle();
};
