#include <jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <string>
#include <thread>
#include <unistd.h>

#include "dynarmic_emu.h"
#include "pe_loader.h"
#include "wince_api.h"
#include "vfs.h"
#include "gps_bridge.h"
#include "gl_bridge.h"

#define TAG "NaviEmu"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

static DynarmicEmu* g_emu = nullptr;
static PELoader* g_loader = nullptr;
static WinCEApi* g_api = nullptr;
static VirtualFS* g_vfs = nullptr;
static GpsBridge* g_gps = nullptr;
static GLBridge* g_gl = nullptr;
static std::thread g_emu_thread;
static bool g_running = false;

static char g_status[512] = "";
static bool g_crashed = false;
static bool g_gl_needs_init = false; // GL thread only
static int g_surface_w = 800, g_surface_h = 480; // GL thread only

static constexpr uint32_t STACK_BASE = 0x60000000;
static constexpr uint32_t STACK_SIZE = 1024 * 1024; // 1MB
static constexpr uint32_t HEAP_BASE  = 0x50000000;
static constexpr uint32_t HEAP_SIZE  = 128 * 1024 * 1024; // 128MB

static void emuThread(std::string exe_path) {
    LOGI("Emulation thread started: %s", exe_path.c_str());
    snprintf(g_status, sizeof(g_status), "Loading: %s", exe_path.c_str());

    // Allocate stack and heap
    g_emu->allocateMemory(STACK_BASE, STACK_SIZE);
    g_emu->allocateMemory(HEAP_BASE, HEAP_SIZE);
    g_emu->initHeap(HEAP_BASE, HEAP_SIZE);
    g_emu->guestAlloc(0x200); // reserved for the command line and entry stub below

    if (!g_loader->load(exe_path, "main.exe")) {
        LOGE("Failed to load PE: %s", exe_path.c_str());
        snprintf(g_status, sizeof(g_status), "FAILED: Cannot load %s", exe_path.c_str());
        while (g_running) usleep(100000);
        return;
    }

    g_api->smoothMap();

    uint32_t entry = g_loader->getEntryPoint();
    uint32_t stack_top = STACK_BASE + STACK_SIZE - 16; // 16-byte aligned

    // Write WinMain args to stack
    // WinMain(hInstance, hPrevInstance, lpCmdLine, nCmdShow)
    uint32_t image_base = g_loader->getImageBase();

    // Put empty wide string for lpCmdLine at a known location
    uint32_t cmdline_addr = HEAP_BASE;
    g_emu->write16(cmdline_addr, 0); // empty wstring

    LOGI("Entry=0x%08X SP=0x%08X ImageBase=0x%08X", entry, stack_top, image_base);
    snprintf(g_status, sizeof(g_status), "Running: entry=0x%08X", entry);

    // Set WinMain args: R0=hInstance, R1=hPrevInstance, R2=lpCmdLine, R3=nCmdShow
    // These will be set by run() initial register setup won't cover this,
    // so we set them before calling run via the emu's registers
    // Actually, we need a wrapper. Let's write a small trampoline in heap memory.
    // Trampoline: set R0-R3 and BL to entry, then SVC #0 to exit

    // Simpler: just modify run() to accept initial register values
    // For now, set R0-R3 in the emu before run()
    // We need to modify run() or set regs after Jit creation

    // The simplest approach: use run() which sets up PC/SP, and we'll set R0-R3
    // through a pre-run callback. For now, patch run() to accept args.
    // Actually, let's just write a small ARM stub in heap:
    // MOV R0, #hInstance (via LDR)
    // MOV R1, #0
    // LDR R2, =cmdline
    // MOV R3, #5
    // BLX entry
    // SVC #0  (exit)

    // Write stub at HEAP_BASE + 0x100
    uint32_t stub_addr = HEAP_BASE + 0x100;
    // ARM mode stub
    uint32_t stub[] = {
        // offset 0: LDR R0, [PC, #20]  ; PC=8, 8+20=28 → image_base
        0xE59F0014,
        // offset 4: MOV R1, #0
        0xE3A01000,
        // offset 8: LDR R2, [PC, #16]  ; PC=16, 16+16=32 → cmdline_addr
        0xE59F2010,
        // offset 12: MOV R3, #5 (SW_SHOW)
        0xE3A03005,
        // offset 16: LDR R4, [PC, #12]  ; PC=24, 24+12=36 → entry
        0xE59F400C,
        // offset 20: BLX R4
        0xE12FFF34,
        // offset 24: SVC #0xFFFFFF (exit marker)
        0xEFFFFFFF,
        // offset 28: image_base
        image_base,
        // offset 32: cmdline_addr
        cmdline_addr,
        // offset 36: entry
        entry,
    };
    g_emu->loadInto(stub_addr, (const uint8_t*)stub, sizeof(stub));
    g_emu->addCodeRange(stub_addr, 28);

    // Register SVC 0xFFFFFF as exit handler
    g_emu->registerSvc(0xFFFFFF, [](uint32_t*, int) -> uint32_t {
        LOGI("WinMain returned via exit SVC");
        return 0;
    }, "EXIT");

    g_emu->run(stub_addr, stack_top);

    snprintf(g_status, sizeof(g_status), "Emulation ended");
    while (g_running) usleep(100000);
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
    g_emu = new DynarmicEmu();
    g_loader = new PELoader(*g_emu);
    g_loader->addDllSearchDir(data_dir + "/DiskA/windows");
    g_loader->addDllSearchDir(data_dir + "/DiskA/Windows");
    g_loader->addDllSearchDir(data_dir + "/DiskA/Application/Navi");
    for (const char* dir : {"/DiskA/application/navi", "/DiskA/application", "/DiskA", "/DiskA2", "/DiskA3/navi", "/DiskA3", ""})
        g_loader->addDllSearchDir(data_dir + dir);
    g_api = new WinCEApi(*g_loader, *g_vfs, *g_gps, *g_emu);
    g_api->registerAll();

    LOGI("Engine initialized (Dynarmic JIT)");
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
    if (g_emu) g_emu->stop();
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
    if (action != 2) LOGI("Touch: action=%d x=%.0f y=%.0f", action, x, y);
    if (g_api) g_api->postTouch(action, x, y);
}

JNIEXPORT void JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeButtonEvent(JNIEnv* env, jobject thiz,
    jint buttonId) {
    LOGI("Button: id=0x%X", buttonId);
    // Hard keys of the head unit: current position, destination, menu
    const uint8_t key = buttonId == 0x10015 ? 0x1F : buttonId == 0x10016 ? 0x38 : buttonId == 0x10017 ? 0x1E : 0;
    if (g_api && key) g_api->headUnitSend({0x60, 2, key, 1});
}

JNIEXPORT jintArray JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeTakeVoice(JNIEnv* env, jobject thiz) {
    const auto ids = g_api ? g_api->takeVoice() : std::vector<int32_t>();
    if (ids.empty()) return nullptr;
    jintArray out = env->NewIntArray((jsize)ids.size());
    if (out) env->SetIntArrayRegion(out, 0, (jsize)ids.size(), ids.data());
    return out;
}

JNIEXPORT void JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeGLInit(JNIEnv* env, jobject thiz,
    jint width, jint height) {
    // The surface can be created before nativeInit(), so defer to the first render
    g_gl_needs_init = true;
}

JNIEXPORT void JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeGLResize(JNIEnv* env, jobject thiz,
    jint width, jint height) {
    g_surface_w = width;
    g_surface_h = height;
}

JNIEXPORT void JNICALL
Java_com_euavn_naviemu_NaviEngine_nativeGLRender(JNIEnv* env, jobject thiz) {
    if (g_gl && g_api) {
        const bool fresh = g_gl_needs_init;
        if (fresh) {
            g_gl->init(800, 480);
            g_gl_needs_init = false;
        }
        g_gl->setSurfaceSize(g_surface_w, g_surface_h);
        g_gl->beginFrame();
        int fw = 0, fh = 0;
        auto* buf = g_api->getFrame(&fw, &fh, fresh);
        g_gl->renderFramebuffer(buf, fw, fh);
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
