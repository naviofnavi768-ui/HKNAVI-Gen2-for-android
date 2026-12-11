#include <jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <string>
#include <thread>
#include <signal.h>
#include <setjmp.h>
#include <unistd.h>

#include "pe_loader.h"
#include "wince_api.h"
#include "vfs.h"
#include "gps_bridge.h"
#include "gl_bridge.h"

#define TAG "NaviEmu"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

static PELoader* g_loader = nullptr;
static WinCEApi* g_api = nullptr;
static VirtualFS* g_vfs = nullptr;
static GpsBridge* g_gps = nullptr;
static GLBridge* g_gl = nullptr;
static std::thread g_emu_thread;
static bool g_running = false;

// Status message shown on screen
static char g_status[512] = "";
static bool g_crashed = false;

// Crash recovery
static sigjmp_buf g_jmpbuf;
static volatile sig_atomic_t g_in_emu = 0;

static void crash_handler(int sig, siginfo_t* info, void* ctx) {
    if (g_in_emu) {
        const char* signame = (sig == SIGSEGV) ? "SIGSEGV" :
                              (sig == SIGBUS)  ? "SIGBUS" :
                              (sig == SIGFPE)  ? "SIGFPE" :
                              (sig == SIGILL)  ? "SIGILL" : "SIGNAL";
        __android_log_print(ANDROID_LOG_ERROR, TAG,
            "Crash: %s at addr=%p", signame, info->si_addr);

        // Format crash info for display
        snprintf(g_status, sizeof(g_status),
            "CRASH: %s @ 0x%08X\nFault addr: %p\nCheck logcat for API trace",
            signame,
            (unsigned int)(uintptr_t)(info->si_addr),
            info->si_addr);
        g_crashed = true;

        siglongjmp(g_jmpbuf, sig);
    }
    // Not in emulation - re-raise
    signal(sig, SIG_DFL);
    raise(sig);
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

    g_gps = new GpsBridge();
    g_gl = new GLBridge();
    g_loader = new PELoader();
    g_api = new WinCEApi(*g_loader, *g_vfs, *g_gps);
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
