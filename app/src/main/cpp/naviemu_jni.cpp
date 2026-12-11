#include <jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <string>
#include <thread>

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

static void emuThread(std::string exe_path) {
    LOGI("Emulation thread started: %s", exe_path.c_str());

    if (!g_loader->load(exe_path, "main.exe")) {
        LOGE("Failed to load PE: %s", exe_path.c_str());
        return;
    }

    uint32_t entry = g_loader->getEntryPoint();
    LOGI("Entry point: 0x%08X", entry);

    // The entry point is an ARM Thumb function.
    // On Android ARM, we can potentially call it directly since both
    // the host and guest are ARM. The PE was loaded with PROT_EXEC.
    // However, WinCE uses different calling conventions and OS structures.
    //
    // For now, we set up a simple execution environment.
    // Full execution requires either:
    // 1. Direct ARM execution with API thunks (best performance)
    // 2. Unicorn/Dynarmic emulation (most compatible)
    //
    // This framework provides the API layer; the execution engine
    // can be swapped in.

    typedef int (*WinMainFunc)(void* hInstance, void* hPrevInstance,
                                char* lpCmdLine, int nCmdShow);

    // Attempt direct execution (ARM-on-ARM)
    // This works because Android ARM can execute WinCE ARM code
    // as long as all API calls are properly intercepted.
    LOGI("Attempting direct ARM execution...");

    // Note: Direct execution requires that all imported functions
    // are properly resolved to our stubs. The PE loader already
    // patches the IAT (Import Address Table) with our function pointers.

    auto entry_func = (WinMainFunc)(uintptr_t)entry;

    // Set up minimal WinCE environment
    // hInstance = image base, lpCmdLine = empty, nCmdShow = SW_SHOW(5)
    void* hInstance = (void*)g_loader->getImageBase();

    LOGI("Calling WinMain at 0x%08X with hInstance=%p", entry, hInstance);

    // This is where execution begins
    // In a real implementation, this would be wrapped with signal handlers
    // to catch any crashes from unimplemented APIs
    // int result = entry_func(hInstance, nullptr, (char*)"", 5);
    // LOGI("WinMain returned: %d", result);

    LOGI("Emulation engine ready. Waiting for execution backend.");
    LOGI("To enable direct execution, the PE's ARM code must run");
    LOGI("with all COREDLL imports resolved to native handlers.");

    // Keep thread alive for GPS/rendering
    while (g_running) {
        usleep(16000); // 60fps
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

    // Set up WinCE filesystem mounts matching speednavi.ini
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
    // Convert Android touch to WinCE WM_LBUTTONDOWN/UP/MOUSEMOVE
    LOGI("Touch: action=%d x=%.0f y=%.0f", action, x, y);
}

JNIEXPORT void JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeButtonEvent(JNIEnv* env, jobject thiz,
    jint buttonId) {
    // Send WinCE button message (현위치=0x10015, 목적지=0x10016, 내비메뉴=0x10017)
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

} // extern "C"
