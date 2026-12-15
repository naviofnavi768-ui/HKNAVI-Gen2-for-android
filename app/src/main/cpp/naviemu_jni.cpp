#include <jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <string>
#include <thread>
#include <signal.h>
#include <setjmp.h>
#include <unistd.h>
#include <ucontext.h>

#include "pe_loader.h"
#include "wince_api.h"
#include "vfs.h"
#include "gps_bridge.h"
#include "gl_bridge.h"
#include "gl_emu.h"

#define TAG "NaviEmu"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

static PELoader* g_loader = nullptr;
static WinCEApi* g_api = nullptr;
static VirtualFS* g_vfs = nullptr;
static GpsBridge* g_gps = nullptr;
static GLBridge* g_gl = nullptr;
static GLEmu* g_gl_emu = nullptr;
static std::vector<uint8_t> g_display_buf;
static std::thread g_emu_thread;
static bool g_running = false;

// Status message shown on screen
static char g_status[512] = "";
static bool g_crashed = false;

// Crash recovery
static sigjmp_buf g_jmpbuf;
static volatile sig_atomic_t g_in_emu = 0;

static int g_sigill_count = 0;
static const int MAX_SIGILL_SKIP = 500000;

#if defined(__arm__) || defined(__ARM_ARCH)
static bool try_emulate_sigill(ucontext_t* uc) {
    auto& mc = uc->uc_mcontext;
    uint32_t pc = mc.arm_pc;
    bool thumb = (mc.arm_cpsr & 0x20) != 0;

    uint8_t* code = (uint8_t*)(uintptr_t)pc;

    // Log the faulting instruction bytes
    __android_log_print(ANDROID_LOG_WARN, TAG,
        "SIGILL at PC=0x%08X (Thumb=%d) bytes: %02X %02X %02X %02X %02X %02X",
        pc, thumb, code[0], code[1], code[2], code[3], code[4], code[5]);

    // Log registers for context
    __android_log_print(ANDROID_LOG_WARN, TAG,
        "  R0=%08X R1=%08X R2=%08X R3=%08X R4=%08X R5=%08X",
        mc.arm_r0, mc.arm_r1, mc.arm_r2, mc.arm_r3, mc.arm_r4, mc.arm_r5);
    __android_log_print(ANDROID_LOG_WARN, TAG,
        "  R6=%08X R7=%08X R8=%08X R9=%08X R10=%08X FP=%08X IP=%08X SP=%08X LR=%08X",
        mc.arm_r6, mc.arm_r7, mc.arm_r8, mc.arm_r9, mc.arm_r10,
        mc.arm_fp, mc.arm_ip, mc.arm_sp, mc.arm_lr);

    if (thumb) {
        uint16_t hw1 = *(uint16_t*)code;

        // Check if 32-bit Thumb-2 instruction
        bool is32 = ((hw1 >> 11) >= 0x1D);
        if (is32) {
            uint16_t hw2 = *(uint16_t*)(code + 2);
            uint32_t insn32 = ((uint32_t)hw1 << 16) | hw2;

            // MRC/MCR (coprocessor): Thumb-2 encoding
            // EE.. or EF.. first halfword
            if ((hw1 & 0xEF00) == 0xEE00) {
                uint32_t coproc = (hw2 >> 8) & 0xF;
                uint32_t opc1 = (hw1 >> 5) & 0x7;  // actually (insn[23:21])
                uint32_t CRn = hw1 & 0xF;
                uint32_t Rt = (hw2 >> 12) & 0xF;
                uint32_t CRm = hw2 & 0xF;
                uint32_t opc2 = (hw2 >> 5) & 0x7;
                bool is_mrc = (hw1 & 0x0010) != 0; // bit 20 = L (read)

                __android_log_print(ANDROID_LOG_INFO, TAG,
                    "  Coprocessor: %s p%d, %d, R%d, c%d, c%d, %d",
                    is_mrc ? "MRC" : "MCR",
                    coproc, opc1, Rt, CRn, CRm, opc2);

                if (coproc == 15) {
                    // Emulate MRC p15 instructions
                    uint32_t val = 0;
                    if (CRn == 13 && CRm == 0 && opc2 == 3) {
                        // Thread ID register (TPIDRURO) - TLS pointer
                        val = 0;
                    } else if (CRn == 0 && CRm == 0 && opc1 == 0) {
                        // Main ID register - return ARMv5TEJ compatible
                        val = 0x41069265;
                    } else if (CRn == 1 && CRm == 0 && opc1 == 0) {
                        // Control register - caches on
                        val = 0x00001005;
                    }

                    if (is_mrc && Rt < 15) {
                        (&mc.arm_r0)[Rt] = val;
                    }
                    mc.arm_pc += 4;
                    return true;
                }
            }

            // SVC (supervisor call) in Thumb-2: 0xDF00..0xDFFF (Thumb-1 SVC)
            // or Thumb-2 form is different
            // Skip unknown 32-bit instruction
            __android_log_print(ANDROID_LOG_WARN, TAG,
                "  Unknown Thumb-2: %04X %04X (32-bit=0x%08X)", hw1, hw2, insn32);
            mc.arm_pc += 4;
            return true;
        } else {
            // 16-bit Thumb instruction
            // SVC: 0xDFxx
            if ((hw1 & 0xFF00) == 0xDF00) {
                uint8_t svc_num = hw1 & 0xFF;
                __android_log_print(ANDROID_LOG_INFO, TAG,
                    "  Thumb SVC #%d - emulating as NOP (R0=0)", svc_num);
                mc.arm_r0 = 0;
                mc.arm_pc += 2;
                return true;
            }

            // BKPT: 0xBExx
            if ((hw1 & 0xFF00) == 0xBE00) {
                __android_log_print(ANDROID_LOG_INFO, TAG, "  BKPT - skipping");
                mc.arm_pc += 2;
                return true;
            }

            // Skip unknown 16-bit
            __android_log_print(ANDROID_LOG_WARN, TAG,
                "  Unknown Thumb-1: %04X - skipping", hw1);
            mc.arm_pc += 2;
            return true;
        }
    } else {
        // ARM mode (32-bit instructions)
        uint32_t insn = *(uint32_t*)code;

        // MRC/MCR: condition | 1110 xxxx ....
        if ((insn & 0x0F000010) == 0x0E000010) {
            uint32_t coproc = (insn >> 8) & 0xF;
            uint32_t Rt = (insn >> 12) & 0xF;
            bool is_mrc = (insn & (1 << 20)) != 0;

            if (coproc == 15 && is_mrc && Rt < 15) {
                (&mc.arm_r0)[Rt] = 0;
                __android_log_print(ANDROID_LOG_INFO, TAG,
                    "  ARM MRC p15 → R%d = 0", Rt);
            }
            mc.arm_pc += 4;
            return true;
        }

        // SVC: 0x0F......
        if ((insn & 0x0F000000) == 0x0F000000) {
            mc.arm_r0 = 0;
            mc.arm_pc += 4;
            return true;
        }

        // Skip unknown ARM instruction
        __android_log_print(ANDROID_LOG_WARN, TAG,
            "  Unknown ARM: %08X - skipping", insn);
        mc.arm_pc += 4;
        return true;
    }
}
#endif

static void crash_handler(int sig, siginfo_t* info, void* ctx) {
    if (!g_in_emu) {
        signal(sig, SIG_DFL);
        raise(sig);
        return;
    }

#if defined(__arm__) || defined(__ARM_ARCH)
    if (sig == SIGILL && g_sigill_count < MAX_SIGILL_SKIP) {
        g_sigill_count++;
        if (try_emulate_sigill((ucontext_t*)ctx)) {
            if (g_sigill_count <= 20 || (g_sigill_count % 1000) == 0) {
                snprintf(g_status, sizeof(g_status),
                    "Running (emulated %d illegal instructions)", g_sigill_count);
            }
            return; // continue execution
        }
    }

    // Signal counters (declared before use by both handlers)
    static int g_bus_count = 0;
    static int g_segv_count = 0;

    // SIGBUS: unaligned memory access — emulate the load/store with byte-by-byte access
    if (sig == SIGBUS && g_bus_count < MAX_SIGILL_SKIP) {
        g_bus_count++;
        auto& mc = ((ucontext_t*)ctx)->uc_mcontext;
        bool thumb = (mc.arm_cpsr & 0x20) != 0;
        uint32_t pc = mc.arm_pc;
        uint8_t* code = (uint8_t*)(uintptr_t)pc;
        uintptr_t fault = (uintptr_t)info->si_addr;

        if (g_bus_count <= 20) {
            __android_log_print(ANDROID_LOG_WARN, TAG,
                "SIGBUS #%d at PC=0x%08X fault=0x%X (unaligned access, emulating)",
                g_bus_count, pc, (uint32_t)fault);
        }

        if (thumb) {
            uint16_t hw = *(uint16_t*)code;
            bool is32 = ((hw >> 11) >= 0x1D);
            if (is32) {
                uint16_t hw2 = *(uint16_t*)(code + 2);
                int rt = (hw2 >> 12) & 0xF;
                // Emulate as unaligned LDR: read 4 bytes individually
                if (rt < 15 && fault) {
                    uint8_t* p = (uint8_t*)fault;
                    uint32_t val = p[0] | (p[1]<<8) | (p[2]<<16) | (p[3]<<24);
                    (&mc.arm_r0)[rt] = val;
                }
                mc.arm_pc += 4;
            } else {
                int rt = hw & 7;
                if (fault) {
                    uint8_t* p = (uint8_t*)fault;
                    uint32_t val = p[0] | (p[1]<<8) | (p[2]<<16) | (p[3]<<24);
                    (&mc.arm_r0)[rt] = val;
                }
                mc.arm_pc += 2;
            }
        } else {
            uint32_t insn = *(uint32_t*)code;
            int rt = (insn >> 12) & 0xF;
            bool is_load = (insn & (1<<20)) != 0;
            if (is_load && rt < 15 && fault) {
                uint8_t* p = (uint8_t*)fault;
                uint32_t val = p[0] | (p[1]<<8) | (p[2]<<16) | (p[3]<<24);
                (&mc.arm_r0)[rt] = val;
            } else if (!is_load && rt < 15 && fault) {
                // Store: write register value byte-by-byte
                uint32_t val = (&mc.arm_r0)[rt];
                uint8_t* p = (uint8_t*)fault;
                p[0] = val & 0xFF; p[1] = (val>>8)&0xFF;
                p[2] = (val>>16)&0xFF; p[3] = (val>>24)&0xFF;
            }
            mc.arm_pc += 4;
        }

        if (g_bus_count <= 20 || (g_bus_count % 1000) == 0) {
            snprintf(g_status, sizeof(g_status),
                "Running (bus=%d segv=%d ill=%d)", g_bus_count, g_segv_count, g_sigill_count);
        }
        return;
    }

    // SIGSEGV on low addresses (NULL pointer dereference from stubbed APIs returning 0):
    // skip the faulting load/store instruction and set destination register to 0.
    if (sig == SIGSEGV && g_segv_count < MAX_SIGILL_SKIP) {
        uintptr_t fault = (uintptr_t)info->si_addr;
        if (fault < 0x100000) {
            g_segv_count++;
            auto& mc = ((ucontext_t*)ctx)->uc_mcontext;
            bool thumb = (mc.arm_cpsr & 0x20) != 0;
            uint32_t pc = mc.arm_pc;
            uint8_t* code = (uint8_t*)(uintptr_t)pc;

            if (g_segv_count <= 20) {
                __android_log_print(ANDROID_LOG_WARN, TAG,
                    "SIGSEGV #%d at PC=0x%08X fault=0x%X bytes=%02X%02X%02X%02X (skipping)",
                    g_segv_count, pc, (uint32_t)fault,
                    code[0], code[1], code[2], code[3]);
            }

            if (thumb) {
                uint16_t hw = *(uint16_t*)code;
                bool is32 = ((hw >> 11) >= 0x1D);
                if (is32) {
                    // For LDR.W Rt,[...]: Rt is bits [15:12] of hw2
                    uint16_t hw2 = *(uint16_t*)(code + 2);
                    int rt = (hw2 >> 12) & 0xF;
                    if (rt < 15) (&mc.arm_r0)[rt] = 0;
                    mc.arm_pc += 4;
                } else {
                    // 16-bit LDR Rt,[...]: Rt is bits [2:0]
                    int rt = hw & 7;
                    (&mc.arm_r0)[rt] = 0;
                    mc.arm_pc += 2;
                }
            } else {
                uint32_t insn = *(uint32_t*)code;
                int rt = (insn >> 12) & 0xF;
                if (rt < 15) (&mc.arm_r0)[rt] = 0;
                mc.arm_pc += 4;
            }

            if (g_segv_count <= 20 || (g_segv_count % 500) == 0) {
                snprintf(g_status, sizeof(g_status),
                    "Running (skipped %d null-ptr, %d illegal)", g_segv_count, g_sigill_count);
            }
            return;
        }
    }
#endif

    const char* signame = (sig == SIGSEGV) ? "SIGSEGV" :
                          (sig == SIGBUS)  ? "SIGBUS" :
                          (sig == SIGFPE)  ? "SIGFPE" :
                          (sig == SIGILL)  ? "SIGILL" : "SIGNAL";
    __android_log_print(ANDROID_LOG_ERROR, TAG,
        "Fatal crash: %s at addr=%p (sigill_count=%d)",
        signame, info->si_addr, g_sigill_count);

    snprintf(g_status, sizeof(g_status),
        "CRASH: %s @ 0x%08X\nFault addr: %p\nIllegal insn emulated: %d\nCheck logcat",
        signame,
        (unsigned int)(uintptr_t)(info->si_addr),
        info->si_addr, g_sigill_count);
    g_crashed = true;

    siglongjmp(g_jmpbuf, sig);
}

static void install_crash_handlers() {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);

    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
}

static void emuThread(std::string exe_path) {
    LOGI("Emulation thread started: %s", exe_path.c_str());
    snprintf(g_status, sizeof(g_status), "Loading: %s", exe_path.c_str());

    if (!g_loader->load(exe_path, "main.exe")) {
        LOGE("Failed to load PE: %s", exe_path.c_str());
        snprintf(g_status, sizeof(g_status), "FAILED: Cannot load %s", exe_path.c_str());
        while (g_running) usleep(100000);
        return;
    }

    uint32_t entry = g_loader->getEntryPoint();
    LOGI("Entry point: 0x%08X", entry);

    // Initialize GL ES 1.1 context on this (emu) thread before calling WinMain
    if (g_gl_emu && g_gl_emu->initContext(800, 480)) {
        LOGI("GL ES 1.1 context ready on emu thread");
        snprintf(g_status, sizeof(g_status), "GL context ready, starting WinMain");
    } else {
        LOGE("Failed to create GL ES 1.1 context");
    }

#if defined(__arm__) || defined(__ARM_ARCH)
    // Direct ARM-on-ARM execution
    // WinCE WinMain: int WinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
    typedef int (*WinMainFunc)(void* hInstance, void* hPrevInstance,
                                void* lpCmdLine, int nCmdShow);

    auto entry_func = (WinMainFunc)(uintptr_t)entry;
    void* hInstance = (void*)g_loader->getImageBase();

    // Empty wide string for lpCmdLine
    static char16_t empty_cmdline[] = {0};

    snprintf(g_status, sizeof(g_status), "Running: entry=0x%08X", entry);
    LOGI("Calling WinMain at 0x%08X hInstance=%p", entry, hInstance);

    install_crash_handlers();

    g_in_emu = 1;
    int jmpval = sigsetjmp(g_jmpbuf, 1);
    if (jmpval == 0) {
        int result = entry_func(hInstance, nullptr, (void*)empty_cmdline, 5);
        LOGI("WinMain returned: %d", result);
        snprintf(g_status, sizeof(g_status), "WinMain returned %d", result);
    } else {
        LOGE("Recovered from crash (signal %d)", jmpval);
    }
    g_in_emu = 0;
#else
    snprintf(g_status, sizeof(g_status),
        "ARM execution not available on this architecture.\n"
        "This app requires an ARM (armeabi-v7a) device.");
    LOGE("Not ARM - cannot execute WinCE binary directly");
#endif

    // Keep thread alive so GPS/rendering continues
    while (g_running) {
        usleep(100000);
    }
}

extern "C" {

JNIEXPORT void JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeInit(JNIEnv* env, jobject thiz,
                                              jstring dataPath) {
    const char* path = env->GetStringUTFChars(dataPath, nullptr);
    std::string data_dir(path);
    env->ReleaseStringUTFChars(dataPath, path);

    LOGI("Initializing with data dir: %s", data_dir.c_str());

    g_vfs = new VirtualFS();
    g_vfs->setRoot(data_dir);

    g_vfs->addMount("\\DiskA", data_dir + "/DiskA");
    g_vfs->addMount("\\DiskA2", data_dir + "/DiskA2");
    g_vfs->addMount("\\DiskA3", data_dir + "/DiskA3");
    g_vfs->addMount("\\MMCMemory\\storage card", data_dir + "/DiskA");
    g_vfs->addMount("\\MMCMemory\\Storage card", data_dir + "/DiskA");
    g_vfs->addMount("\\windows", data_dir + "/DiskA/windows");
    g_vfs->addMount("\\Windows", data_dir + "/DiskA/windows");
    g_vfs->addMount("\\USER", data_dir + "/USER");
    g_vfs->addMount("D:", data_dir + "/DiskA");
    g_vfs->addMount("D:\\", data_dir + "/DiskA");

    g_gps = new GpsBridge();
    g_gl = new GLBridge();
    g_gl_emu = new GLEmu();
    g_display_buf.resize(800 * 480 * 4);
    g_loader = new PELoader();
    g_loader->addDllSearchDir(data_dir + "/DiskA/windows");
    g_loader->addDllSearchDir(data_dir + "/DiskA/Windows");
    g_loader->addDllSearchDir(data_dir + "/DiskA/Application/Navi");
    g_loader->addDllSearchDir(data_dir);
    g_api = new WinCEApi(*g_loader, *g_vfs, *g_gps);
    g_api->setGLEmu(g_gl_emu);
    g_api->registerAll();

    LOGI("Engine initialized");
}

JNIEXPORT void JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeStart(JNIEnv* env, jobject thiz,
                                               jstring exePath) {
    const char* path = env->GetStringUTFChars(exePath, nullptr);
    std::string exe(path);
    env->ReleaseStringUTFChars(exePath, path);

    g_running = true;
    g_crashed = false;
    g_status[0] = 0;
    g_emu_thread = std::thread(emuThread, exe);
    g_emu_thread.detach();
}

JNIEXPORT void JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeStop(JNIEnv* env, jobject thiz) {
    g_running = false;
}

JNIEXPORT void JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeUpdateGps(JNIEnv* env, jobject thiz,
    jdouble lat, jdouble lon, jdouble alt,
    jfloat speed, jfloat bearing, jfloat accuracy,
    jint satellites, jboolean fix) {
    if (g_gps) {
        g_gps->updateLocation(lat, lon, alt, speed, bearing, accuracy,
                             satellites, fix);
    }
}

JNIEXPORT void JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeTouchEvent(JNIEnv* env, jobject thiz,
    jint action, jfloat x, jfloat y) {
    LOGI("Touch: action=%d x=%.0f y=%.0f", action, x, y);
}

JNIEXPORT void JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeButtonEvent(JNIEnv* env, jobject thiz,
    jint buttonId) {
    LOGI("Button: id=0x%X", buttonId);
}

JNIEXPORT void JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeGLInit(JNIEnv* env, jobject thiz,
    jint width, jint height) {
    if (g_gl) {
        g_gl->init(width, height);
    }
}

JNIEXPORT void JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeGLRender(JNIEnv* env, jobject thiz) {
    if (g_gl) {
        g_gl->beginFrame();
        int fw = 0, fh = 0;
        if (g_gl_emu && g_gl_emu->getFrame(g_display_buf.data(), &fw, &fh)) {
            g_gl->renderFramebuffer(g_display_buf.data(), fw, fh);
        }
        g_gl->endFrame();
    }
}

JNIEXPORT jstring JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeGetStatus(JNIEnv* env, jobject thiz) {
    return env->NewStringUTF(g_status);
}

JNIEXPORT jboolean JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeHasCrashed(JNIEnv* env, jobject thiz) {
    return g_crashed ? JNI_TRUE : JNI_FALSE;
}

} // extern "C"
