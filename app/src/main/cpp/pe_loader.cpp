#include "pe_loader.h"
#include "dynarmic_emu.h"
#include "coredll_ordinals.h"
#include <android/log.h>
#include <dirent.h>
#include <cstring>
#include <fstream>
#include <algorithm>
#include <iterator>
#include <deque>

#define TAG "PELoader"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

PELoader::PELoader(DynarmicEmu& emu) : emu_(emu) {
    emu_.allocateMemory(THUNK_BASE, THUNK_REGION_SIZE);
    emu_.addCodeRange(THUNK_BASE, THUNK_REGION_SIZE);
    LOGI("Thunk region allocated at %08x (%u KB)", THUNK_BASE, THUNK_REGION_SIZE / 1024);
}

PELoader::~PELoader() {}

uint32_t PELoader::generateThunk(int svc_num) {
    // ARM mode thunk (8 bytes): SVC #N; BX LR
    uint32_t addr = THUNK_BASE + thunk_offset_;
    uint32_t svc_insn = 0xEF000000 | (svc_num & 0x00FFFFFF);
    uint32_t bx_lr    = 0xE12FFF1E;
    emu_.write32(addr, svc_insn);
    emu_.write32(addr + 4, bx_lr);
    thunk_offset_ += 8;
    return addr; // ARM mode (bit 0 = 0)
}

bool PELoader::load(const std::string& path, const std::string& name) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        LOGE("Cannot open: %s", path.c_str());
        return false;
    }

    size_t file_size = file.tellg();
    file.seekg(0);
    std::vector<uint8_t> file_data(file_size);
    file.read((char*)file_data.data(), file_size);

    LoadedModule mod;
    mod.name = name.empty() ? path : name;
    mod.is_dll = false;

    if (!parseAndLoad(file_data.data(), file_size, mod)) {
        return false;
    }

    uint32_t delta = mod.base_va - mod.image_base;
    if (delta != 0) {
        LOGI("Applying relocations: delta=0x%08X", delta);
        applyRelocations(mod, delta);
    }

    resolveImports(mod);

    LOGI("Loaded %s: base_va=%08x size=%u entry=+0x%X",
         mod.name.c_str(), mod.base_va, mod.size, mod.entry_point);

    modules_.push_back(mod);
    return true;
}

static std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), ::tolower);
    return s;
}

void PELoader::useRealDll(const std::string& name) { real_dlls_.push_back(lower(name)); }

std::string PELoader::findDll(const std::string& name) const {
    std::string file = lower(name.substr(name.find_last_of("\\/") + 1));
    if (file.empty()) return "";
    if (file.find('.') == std::string::npos) file += ".dll";
    for (auto& dir : dll_dirs_) {
        DIR* d = opendir(dir.c_str());
        if (!d) continue;
        std::string found;
        while (dirent* e = readdir(d))
            if (lower(e->d_name) == file) { found = dir + "/" + e->d_name; break; }
        closedir(d);
        if (!found.empty()) return found;
    }
    return "";
}

uint32_t PELoader::loadDll(const std::string& name) {
    const std::string file = lower(name.substr(name.find_last_of("\\/") + 1));
    if (uint32_t base = getModuleBase(file)) return base;
    // Files we have tried before, so that DLLs importing each other come to an end
    if (!dll_tried_.insert(file).second) return 0;

    const std::string path = findDll(file);
    std::ifstream in(path, std::ios::binary);
    if (path.empty() || !in) {
        LOGW("DLL not found: %s", file.c_str());
        return 0;
    }
    const std::vector<uint8_t> data{std::istreambuf_iterator<char>(in), {}};
    LoadedModule mod;
    mod.name = file;
    mod.is_dll = true;
    if (!parseAndLoad(data.data(), data.size(), mod)) return 0;
    if (mod.base_va != mod.image_base) applyRelocations(mod, mod.base_va - mod.image_base);
    modules_.push_back(mod); // before its imports, which may lead back here
    resolveImports(mod);
    if (mod.entry_point) dll_entries_.push_back({mod.base_va, entryAddress(mod)});
    LOGI("Loaded DLL %s at %08X", path.c_str(), mod.base_va);
    return mod.base_va;
}

uint32_t PELoader::getExport(uint32_t module_base, const std::string& name, uint32_t ordinal) const {
    const LoadedModule* mod = nullptr;
    for (auto& m : modules_) if (m.is_dll && m.base_va == module_base) mod = &m;
    if (!mod) return 0;
    const uint8_t* base = emu_.getMemPtr(mod->base_va);
    auto* pe = (const PE_FILE_HEADER*)(base + ((const DOS_HEADER*)base)->e_lfanew);
    auto* opt = (const PE_OPTIONAL_HEADER32*)(pe + 1);
    auto* dir = (const DATA_DIRECTORY*)(opt + 1);
    if (opt->NumberOfRvaAndSizes < 1 || !dir->VirtualAddress || dir->VirtualAddress + 40 > mod->size) return 0;
    auto* e = (const uint32_t*)(base + dir->VirtualAddress); // IMAGE_EXPORT_DIRECTORY
    const uint32_t count = e[5], names = e[6];
    if (e[7] + (uint64_t)count * 4 > mod->size || e[8] + (uint64_t)names * 4 > mod->size ||
        e[9] + (uint64_t)names * 2 > mod->size) return 0;
    uint32_t index = ordinal - e[4];
    if (!name.empty()) {
        index = count;
        for (uint32_t i = 0; i < names && index == count; i++) {
            const uint32_t at = ((const uint32_t*)(base + e[8]))[i];
            if (at < mod->size && name == (const char*)(base + at)) index = ((const uint16_t*)(base + e[9]))[i];
        }
    }
    if (index >= count) return 0;
    const uint32_t rva = ((const uint32_t*)(base + e[7]))[index];
    // An address inside the export directory is the name of a function in another DLL
    if (!rva || rva - dir->VirtualAddress < dir->Size) return 0;
    return mod->base_va + rva;
}

const PELoader::LoadedModule* PELoader::exe() const {
    for (auto& m : modules_) if (!m.is_dll) return &m;
    return nullptr;
}

bool PELoader::parseAndLoad(const uint8_t* file_data, size_t file_size, LoadedModule& mod) {
    auto* dos = (const DOS_HEADER*)file_data;
    if (dos->e_magic != 0x5A4D) {
        LOGE("Invalid MZ signature");
        return false;
    }

    auto* pe = (const PE_FILE_HEADER*)(file_data + dos->e_lfanew);
    if (pe->Signature != 0x00004550) {
        LOGE("Invalid PE signature");
        return false;
    }

    if (pe->Machine != 0x01C2 && pe->Machine != 0x01C0) {
        LOGE("Not ARM PE: machine=0x%04X", pe->Machine);
        return false;
    }

    LOGI("PE Machine=0x%04X, Sections=%d", pe->Machine, pe->NumberOfSections);

    auto* opt = (const PE_OPTIONAL_HEADER32*)((const uint8_t*)pe + sizeof(PE_FILE_HEADER));
    mod.image_base = opt->ImageBase;
    mod.size = opt->SizeOfImage;
    mod.entry_point = opt->AddressOfEntryPoint;

    // Use the original ImageBase as the VA in emulator memory, or another place if it is taken
    mod.base_va = mod.image_base;
    if (mod.is_dll && emu_.findFree(mod.size, mod.image_base, mod.image_base + mod.size + 0xFFFF) != mod.image_base) {
        mod.base_va = emu_.findFree(mod.size, 0x10000000, 0x50000000);
        auto* dirs = (const DATA_DIRECTORY*)(opt + 1);
        if (!mod.base_va || opt->NumberOfRvaAndSizes < 6 || !dirs[5].VirtualAddress) {
            LOGE("%s cannot be moved from %08X", mod.name.c_str(), mod.image_base);
            return false;
        }
    }

    LOGI("PE ImageBase=0x%08X, SizeOfImage=0x%X, EntryPoint=0x%X",
         mod.image_base, mod.size, mod.entry_point);

    // Allocate emulator memory for the image
    if (!emu_.allocateMemory(mod.base_va, mod.size)) {
        LOGE("Failed to allocate emu memory for image at %08x (%u bytes)", mod.base_va, mod.size);
        return false;
    }

    // Copy headers
    uint32_t hdr_size = std::min((uint32_t)opt->SizeOfHeaders, (uint32_t)file_size);
    emu_.loadInto(mod.base_va, file_data, hdr_size);

    // Copy sections
    auto* sections = (const SECTION_HEADER*)((const uint8_t*)opt + pe->SizeOfOptionalHeader);
    for (int i = 0; i < pe->NumberOfSections; i++) {
        auto& sec = sections[i];
        if (sec.SizeOfRawData > 0 && sec.PointerToRawData + sec.SizeOfRawData <= file_size) {
            uint32_t copy_size = std::min(sec.SizeOfRawData, sec.VirtualSize);
            emu_.loadInto(mod.base_va + sec.VirtualAddress,
                         file_data + sec.PointerToRawData, copy_size);
        }
        if (sec.Characteristics & 0x20000000) // IMAGE_SCN_MEM_EXECUTE
            emu_.addCodeRange(mod.base_va + sec.VirtualAddress, sec.VirtualSize);
        LOGI("  Section %.8s: VA=0x%08X VSize=0x%X RawSize=0x%X",
             sec.Name, sec.VirtualAddress, sec.VirtualSize, sec.SizeOfRawData);
    }

    return true;
}

bool PELoader::resolveImports(LoadedModule& mod) {
    uint8_t* base = emu_.getMemPtr(mod.base_va);
    if (!base) return false;

    auto* dos = (const DOS_HEADER*)base;
    auto* pe = (const PE_FILE_HEADER*)(base + dos->e_lfanew);
    auto* opt = (const PE_OPTIONAL_HEADER32*)((uint8_t*)pe + sizeof(PE_FILE_HEADER));

    if (opt->NumberOfRvaAndSizes < 2) return true;

    auto* dirs = (const DATA_DIRECTORY*)((uint8_t*)opt + offsetof(PE_OPTIONAL_HEADER32, NumberOfRvaAndSizes) + 4);
    if (dirs[1].VirtualAddress == 0) return true;

    auto* imp = (IMPORT_DESCRIPTOR*)(base + dirs[1].VirtualAddress);
    int resolved = 0, unresolved = 0;

    while (imp->Name != 0) {
        const char* dll_name = (const char*)(base + imp->Name);
        LOGI("  Import DLL: %s", dll_name);
        // Use the file for the DLLs asked for, and for what they need that we have nothing of
        const std::string dll_key = lower(dll_name);
        const bool wanted = std::find(real_dlls_.begin(), real_dlls_.end(), dll_key) != real_dlls_.end();
        const uint32_t real = wanted || (mod.is_dll && !api_handlers_.count(dll_key)) ? loadDll(dll_name) : 0;

        uint32_t* thunk = (uint32_t*)(base + imp->FirstThunk);
        uint32_t* orig = imp->OriginalFirstThunk ?
            (uint32_t*)(base + imp->OriginalFirstThunk) : thunk;

        while (*orig != 0) {
            const char* func_name = nullptr;
            uint16_t ordinal = 0;

            if (*orig & 0x80000000) {
                ordinal = *orig & 0xFFFF;
            } else {
                func_name = (const char*)(base + *orig + 2);
            }

            if (!func_name) {
                std::string dl = dll_name;
                std::transform(dl.begin(), dl.end(), dl.begin(), ::tolower);
                auto& names = ordinalNames(dl);
                auto nit = names.find(ordinal);
                if (nit != names.end()) func_name = nit->second.c_str();
            }

            uint32_t addr = 0;
            if (func_name) {
                if (real && !api_thunks_.count(dll_key + "!" + func_name)) addr = getExport(real, func_name, 0);
                if (!addr) addr = resolveApiAddress(dll_name, func_name);
                if (addr == 0) {
                    LOGW("  UNRESOLVED: %s!%s", dll_name, func_name);
                    unresolved++;
                } else {
                    resolved++;
                }
            } else if (real && (addr = getExport(real, "", ordinal))) {
                resolved++;
            } else {
                LOGW("  UNRESOLVED ordinal: %s!#%u", dll_name, ordinal);
                unresolved++;
            }

            if (addr == 0) {
                // Stub thunk: SVC with a handler that returns 0
                int svc = next_svc_++;
                emu_.registerSvc(svc, [](uint32_t*, int) -> uint32_t { return 0; },
                                 func_name ? func_name : "?stub");
                addr = generateThunk(svc);
            }

            *thunk = addr;
            thunk++;
            orig++;
        }
        imp++;
    }

    LOGI("Import resolution: %d resolved, %d unresolved (stubbed)", resolved, unresolved);
    return true;
}

bool PELoader::applyRelocations(LoadedModule& mod, uint32_t delta) {
    uint8_t* base = emu_.getMemPtr(mod.base_va);
    if (!base) return false;

    auto* dos = (const DOS_HEADER*)base;
    auto* pe = (const PE_FILE_HEADER*)(base + dos->e_lfanew);
    auto* opt = (const PE_OPTIONAL_HEADER32*)((uint8_t*)pe + sizeof(PE_FILE_HEADER));

    if (opt->NumberOfRvaAndSizes < 6) return true;

    auto* dirs = (const DATA_DIRECTORY*)((uint8_t*)opt + offsetof(PE_OPTIONAL_HEADER32, NumberOfRvaAndSizes) + 4);
    if (dirs[5].VirtualAddress == 0) return true;

    uint8_t* reloc = base + dirs[5].VirtualAddress;
    uint8_t* reloc_end = reloc + dirs[5].Size;
    int count = 0;

    while (reloc < reloc_end) {
        auto* block = (BASE_RELOCATION*)reloc;
        if (block->SizeOfBlock == 0) break;

        uint16_t* entries = (uint16_t*)(reloc + sizeof(BASE_RELOCATION));
        int num = (block->SizeOfBlock - sizeof(BASE_RELOCATION)) / 2;

        for (int i = 0; i < num; i++) {
            uint16_t type = entries[i] >> 12;
            uint16_t offset = entries[i] & 0xFFF;

            if (type == 3) { // IMAGE_REL_BASED_HIGHLOW
                uint32_t* target = (uint32_t*)(base + block->VirtualAddress + offset);
                *target += delta;
                count++;
            }
        }
        reloc += block->SizeOfBlock;
    }

    LOGI("Applied %d relocations", count);
    return true;
}

void PELoader::registerApi(const std::string& dll, const std::string& func, ApiFunction handler) {
    std::string dll_lower = dll;
    std::transform(dll_lower.begin(), dll_lower.end(), dll_lower.begin(), ::tolower);
    api_handlers_[dll_lower][func] = handler;
}

void PELoader::traceCalls(int calls) {
    trace_left_ = calls;
    trace_tid_ = emu_.currentThread();
}

void PELoader::registerNative(const std::string& dll, const std::string& func,
                              const std::vector<uint32_t>& code) {
    std::string key = dll;
    std::transform(key.begin(), key.end(), key.begin(), ::tolower);
    const uint32_t addr = THUNK_BASE + thunk_offset_;
    for (uint32_t word : code) {
        emu_.write32(THUNK_BASE + thunk_offset_, word);
        thunk_offset_ += 4;
    }
    api_thunks_[key + "!" + func] = addr;
}

uint32_t PELoader::resolveApiAddress(const std::string& dll, const std::string& func) {
    std::string dll_lower = dll;
    std::transform(dll_lower.begin(), dll_lower.end(), dll_lower.begin(), ::tolower);

    auto native = api_thunks_.find(dll_lower + "!" + func);
    if (native != api_thunks_.end()) return native->second;

    auto it = api_handlers_.find(dll_lower);
    if (it != api_handlers_.end()) {
        auto fit = it->second.find(func);
        if (fit != it->second.end()) {
            std::string key = dll_lower + "!" + func;
            auto kit = api_thunks_.find(key);
            if (kit != api_thunks_.end()) return kit->second;

            if (next_svc_ >= MAX_DISPATCH_SLOTS) {
                LOGE("SVC table full!");
                return 0;
            }

            int svc = next_svc_++;
            static int call_count = 0;
            static std::deque<std::string> name_storage;
            name_storage.push_back(key);
            const char* stored_name = name_storage.back().c_str();

            emu_.registerSvc(svc, [this, handler = fit->second, stored_name, seen = false](uint32_t* args, int nargs) mutable -> uint32_t {
                if (!seen) {
                    seen = true;
                    __android_log_print(ANDROID_LOG_INFO, "PELoader", "FIRST CALL: %s", stored_name);
                }
                // Waiting calls are re-issued until they finish and would use up the trace
                if (trace_left_ <= 0 || emu_.currentThread() != trace_tid_ ||
                    strstr(stored_name, "GetMessage") || strstr(stored_name, "WaitFor"))
                    return handler(args, nargs);
                trace_left_--;
                uint32_t in[10];
                std::copy_n(args, 10, in);
                const uint32_t caller = emu_.svcCaller();
                const uint32_t ret = handler(args, nargs);
                const char* bang = strchr(stored_name, '!');
                __android_log_print(ANDROID_LOG_INFO, "Trace",
                    "%08X %s(%X %X %X %X %X %X %X %X %X %X) = %X", caller, bang ? bang + 1 : stored_name,
                    in[0], in[1], in[2], in[3], in[4], in[5], in[6], in[7], in[8], in[9], ret);
                return ret;
            }, stored_name);

            uint32_t addr = generateThunk(svc);
            api_thunks_[key] = addr;
            return addr;
        }
    }
    return 0;
}

const std::unordered_map<uint32_t, std::string>& PELoader::ordinalNames(const std::string& dll_lower) {
    auto cit = ordinal_cache_.find(dll_lower);
    if (cit != ordinal_cache_.end()) return cit->second;
    auto& out = ordinal_cache_[dll_lower];

    std::vector<uint8_t> f;
    std::string found;
    for (auto& dir : dll_dirs_) {
        for (const std::string& n : {dll_lower, std::string("COREDLL.dll"), std::string("coredll.dll")}) {
            if (n != dll_lower && dll_lower != "coredll.dll") continue;
            std::ifstream in(dir + "/" + n, std::ios::binary);
            if (!in) continue;
            f.assign(std::istreambuf_iterator<char>(in), {});
            found = dir + "/" + n;
            break;
        }
        if (!f.empty()) break;
    }
    if (f.size() < 0x200) {
        if (dll_lower == "coredll.dll") {
            for (auto& e : kCoredllOrdinals) out[e.ord] = e.name;
            LOGI("Using built-in WinCE 6.0 coredll ordinal table (%zu names)", out.size());
        } else if (dll_lower == "libgles_cm.dll") {
            // Khronos libGLES_CM.def ordinals: 1-25 are EGL, GL starts at 26
            static const struct { uint32_t ord; const char* name; } kGlesOrdinals[] = {
                {1,"eglChooseConfig"},{2,"eglCopyBuffers"},{3,"eglCreateContext"},
                {4,"eglCreatePbufferSurface"},{5,"eglCreatePixmapSurface"},
                {6,"eglCreateWindowSurface"},{7,"eglDestroyContext"},{8,"eglDestroySurface"},
                {9,"eglGetConfigAttrib"},{10,"eglGetConfigs"},{11,"eglGetCurrentContext"},
                {12,"eglGetCurrentDisplay"},{13,"eglGetCurrentSurface"},{14,"eglGetDisplay"},
                {15,"eglGetError"},{16,"eglGetProcAddress"},{17,"eglInitialize"},
                {18,"eglMakeCurrent"},{19,"eglQueryContext"},{20,"eglQueryString"},
                {21,"eglQuerySurface"},{22,"eglSwapBuffers"},{23,"eglTerminate"},
                {24,"eglWaitGL"},{25,"eglWaitNative"},{26,"glActiveTexture"},{27,"glAlphaFunc"},
                {28,"glAlphaFuncx"},{29,"glBindTexture"},{30,"glBlendFunc"},{31,"glClear"},
                {32,"glClearColor"},{33,"glClearColorx"},{34,"glClearDepthf"},
                {35,"glClearDepthx"},{36,"glClearStencil"},{37,"glClientActiveTexture"},
                {38,"glColor4f"},{39,"glColor4x"},{40,"glColorMask"},{41,"glColorPointer"},
                {42,"glCompressedTexImage2D"},{43,"glCompressedTexSubImage2D"},
                {44,"glCopyTexImage2D"},{45,"glCopyTexSubImage2D"},{46,"glCullFace"},
                {47,"glDeleteTextures"},{48,"glDepthFunc"},{49,"glDepthMask"},
                {50,"glDepthRangef"},{51,"glDepthRangex"},{52,"glDisable"},
                {53,"glDisableClientState"},{54,"glDrawArrays"},{55,"glDrawElements"},
                {56,"glEnable"},{57,"glEnableClientState"},{58,"glFinish"},{59,"glFlush"},
                {60,"glFogf"},{61,"glFogfv"},{62,"glFogx"},{63,"glFogxv"},{64,"glFrontFace"},
                {65,"glFrustumf"},{66,"glFrustumx"},{67,"glGenTextures"},{68,"glGetError"},
                {69,"glGetIntegerv"},{70,"glGetString"},{71,"glHint"},{72,"glLightModelf"},
                {73,"glLightModelfv"},{74,"glLightModelx"},{75,"glLightModelxv"},
                {76,"glLightf"},{77,"glLightfv"},{78,"glLightx"},{79,"glLightxv"},
                {80,"glLineWidth"},{81,"glLineWidthx"},{82,"glLoadIdentity"},
                {83,"glLoadMatrixf"},{84,"glLoadMatrixx"},{85,"glLogicOp"},{86,"glMaterialf"},
                {87,"glMaterialfv"},{88,"glMaterialx"},{89,"glMaterialxv"},{90,"glMatrixMode"},
                {91,"glMultMatrixf"},{92,"glMultMatrixx"},{93,"glMultiTexCoord4f"},
                {94,"glMultiTexCoord4x"},{95,"glNormal3f"},{96,"glNormal3x"},
                {97,"glNormalPointer"},{98,"glOrthof"},{99,"glOrthox"},{100,"glPixelStorei"},
                {101,"glPointSize"},{102,"glPointSizex"},{103,"glPolygonOffset"},
                {104,"glPolygonOffsetx"},{105,"glPopMatrix"},{106,"glPushMatrix"},
                {107,"glReadPixels"},{108,"glRotatef"},{109,"glRotatex"},
                {110,"glSampleCoverage"},{111,"glSampleCoveragex"},{112,"glScalef"},
                {113,"glScalex"},{114,"glScissor"},{115,"glShadeModel"},{116,"glStencilFunc"},
                {117,"glStencilMask"},{118,"glStencilOp"},{119,"glTexCoordPointer"},
                {120,"glTexEnvf"},{121,"glTexEnvfv"},{122,"glTexEnvx"},{123,"glTexEnvxv"},
                {124,"glTexImage2D"},{125,"glTexParameterf"},{126,"glTexParameterx"},
                {127,"glTexSubImage2D"},{128,"glTranslatef"},{129,"glTranslatex"},
                {130,"glVertexPointer"},{131,"glViewport"},{132,"eglSwapInterval"},
                {133,"eglSurfaceAttrib"},{134,"eglBindTexImage"},{135,"eglReleaseTexImage"},
                {136,"glBindBuffer"},{137,"glBufferData"},{138,"glBufferSubData"},
                {139,"glClipPlanef"},{140,"glClipPlanex"},{141,"glColor4ub"},
                {142,"glDeleteBuffers"},{143,"glGetBooleanv"},{144,"glGetBufferParameteriv"},
                {145,"glGetClipPlanef"},{146,"glGetClipPlanex"},{147,"glGenBuffers"},
                {148,"glGetFixedv"},{149,"glGetFloatv"},{150,"glGetLightfv"},
                {151,"glGetLightxv"},{152,"glGetMaterialfv"},{153,"glGetMaterialxv"},
                {154,"glGetPointerv"},{155,"glGetTexEnviv"},{156,"glGetTexEnvfv"},
                {157,"glGetTexEnvxv"},{158,"glGetTexParameteriv"},{159,"glGetTexParameterfv"},
                {160,"glGetTexParameterxv"},{161,"glIsBuffer"},{162,"glIsEnabled"},
                {163,"glIsTexture"},{164,"glPointParameterf"},{165,"glPointParameterfv"},
                {166,"glPointParameterx"},{167,"glPointParameterxv"},
                {168,"glPointSizePointerOES"},{169,"glTexEnvi"},{170,"glTexParameteri"},
                {171,"glTexParameterfv"},{172,"glTexParameteriv"},{173,"glTexParameterxv"},
                {174,"glTexEnviv"},
            };
            for (auto& e : kGlesOrdinals) out[e.ord] = e.name;
            LOGI("Using built-in WinCE OpenGL ES 1.1 ordinal table (%zu names)", out.size());
        } else {
            LOGW("No %s found for ordinal names", dll_lower.c_str());
        }
        return out;
    }

    auto* dos = (const DOS_HEADER*)f.data();
    if (dos->e_magic != 0x5A4D || dos->e_lfanew + 0x200 > f.size()) return out;
    auto* pe = (const PE_FILE_HEADER*)(f.data() + dos->e_lfanew);
    auto* opt = (const PE_OPTIONAL_HEADER32*)((uint8_t*)pe + sizeof(PE_FILE_HEADER));
    auto* dirs = (const DATA_DIRECTORY*)((uint8_t*)opt + offsetof(PE_OPTIONAL_HEADER32, NumberOfRvaAndSizes) + 4);
    auto* secs = (const SECTION_HEADER*)((uint8_t*)opt + pe->SizeOfOptionalHeader);
    int nsec = pe->NumberOfSections;

    auto rva2off = [&](uint32_t rva) -> int64_t {
        for (int i = 0; i < nsec; i++) {
            uint32_t sz = std::max(secs[i].VirtualSize, secs[i].SizeOfRawData);
            if (rva >= secs[i].VirtualAddress && rva < secs[i].VirtualAddress + sz) {
                int64_t o = (int64_t)rva - secs[i].VirtualAddress + secs[i].PointerToRawData;
                return o < (int64_t)f.size() ? o : -1;
            }
        }
        return -1;
    };

    int64_t eo = rva2off(dirs[0].VirtualAddress);
    if (dirs[0].VirtualAddress == 0 || eo < 0) return out;
    const uint32_t* ed = (const uint32_t*)(f.data() + eo);
    uint32_t base_ord = ed[4], nnames = ed[6];
    int64_t no = rva2off(ed[8]), oo = rva2off(ed[9]);
    if (no < 0 || oo < 0) return out;
    for (uint32_t i = 0; i < nnames; i++) {
        uint32_t nrva = ((const uint32_t*)(f.data() + no))[i];
        uint16_t idx = ((const uint16_t*)(f.data() + oo))[i];
        int64_t so = rva2off(nrva);
        if (so < 0) continue;
        out[idx + base_ord] = (const char*)(f.data() + so);
    }
    LOGI("Read %zu export names from %s", out.size(), found.c_str());
    return out;
}

uint32_t PELoader::entryAddress(const LoadedModule& mod) const {
    uint32_t ep_va = mod.base_va + mod.entry_point;
    if (ep_va & 1) return ep_va;
    // Check if entry point code looks like ARM or Thumb
    uint8_t* ep = emu_.getMemPtr(ep_va);
    if (!ep) return ep_va | 1; // default Thumb
    bool arm_mode = (ep[3] & 0xF0) == 0xE0;
    return ep_va | (arm_mode ? 0 : 1);
}

uint32_t PELoader::getEntryPoint() const { return exe() ? entryAddress(*exe()) : 0; }
uint32_t PELoader::getImageBase() const { return exe() ? exe()->base_va : 0; }
uint32_t PELoader::getImageSize() const { return exe() ? exe()->size : 0; }

uint32_t PELoader::getModuleBase(const std::string& name) const {
    std::string nl = name;
    std::transform(nl.begin(), nl.end(), nl.begin(), ::tolower);
    for (auto& m : modules_) {
        std::string ml = m.name;
        std::transform(ml.begin(), ml.end(), ml.begin(), ::tolower);
        if (ml == nl) return m.base_va;
    }
    return 0;
}
