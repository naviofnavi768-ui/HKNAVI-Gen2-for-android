#include "pe_loader.h"
#include "dynarmic_emu.h"
#include "coredll_ordinals.h"
#include <android/log.h>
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

bool PELoader::loadDll(const std::string& path, const std::string& name) {
    for (auto& m : modules_) {
        std::string ml = m.name, nl = name;
        std::transform(ml.begin(), ml.end(), ml.begin(), ::tolower);
        std::transform(nl.begin(), nl.end(), nl.begin(), ::tolower);
        if (ml == nl) return true;
    }

    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        LOGI("DLL not found (will use API stubs): %s", name.c_str());
        return false;
    }

    size_t file_size = file.tellg();
    file.seekg(0);
    std::vector<uint8_t> file_data(file_size);
    file.read((char*)file_data.data(), file_size);

    LoadedModule mod;
    mod.name = name;
    mod.is_dll = true;

    if (!parseAndLoad(file_data.data(), file_size, mod)) {
        return false;
    }

    uint32_t delta = mod.base_va - mod.image_base;
    if (delta != 0) applyRelocations(mod, delta);
    resolveImports(mod);
    modules_.push_back(mod);
    LOGI("Loaded DLL %s at VA=%08x", name.c_str(), mod.base_va);
    return true;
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

    // Use the original ImageBase as the VA in emulator memory
    mod.base_va = mod.image_base;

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
                addr = resolveApiAddress(dll_name, func_name);
                if (addr == 0) {
                    LOGW("  UNRESOLVED: %s!%s", dll_name, func_name);
                    unresolved++;
                } else {
                    resolved++;
                }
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

uint32_t PELoader::resolveApiAddress(const std::string& dll, const std::string& func) {
    std::string dll_lower = dll;
    std::transform(dll_lower.begin(), dll_lower.end(), dll_lower.begin(), ::tolower);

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

            emu_.registerSvc(svc, [handler = fit->second, stored_name](uint32_t* args, int nargs) -> uint32_t {
                static int total = 0;
                static std::unordered_map<const char*, bool> seen;
                total++;
                if (!seen[stored_name]) {
                    seen[stored_name] = true;
                    __android_log_print(ANDROID_LOG_INFO, "PELoader",
                        "FIRST CALL: %s (at total=%d)", stored_name, total);
                }
                if (total <= 100 || (total % 50000) == 0) {
                    __android_log_print(ANDROID_LOG_INFO, "PELoader",
                        "API call: %s (total=%d)", stored_name, total);
                }
                return handler(args, nargs);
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
            static const struct { uint32_t ord; const char* name; } kGlesOrdinals[] = {
                {1,"glAlphaFunc"},{3,"glBindTexture"},{6,"glBlendFunc"},
                {10,"glClear"},{14,"glClearColor"},{15,"glClearDepthf"},
                {17,"glColor4f"},{18,"glColor4ub"},{22,"glColorPointer"},
                {29,"glDeleteTextures"},{30,"glDepthFunc"},{31,"glDepthMask"},
                {32,"glDepthRangef"},{38,"glDisable"},{41,"glDisableClientState"},
                {42,"glDrawArrays"},{47,"glEnable"},{48,"glEnableClientState"},
                {49,"glFinish"},{52,"glFrustumf"},{53,"glGenTextures"},
                {54,"glGetError"},{55,"glGetFloatv"},{56,"glGetIntegerv"},
                {57,"glGetString"},{60,"glHint"},{61,"glLightfv"},
                {64,"glLoadIdentity"},{65,"glLoadMatrixf"},{67,"glMaterialf"},
                {68,"glMaterialfv"},{71,"glMatrixMode"},{80,"glNormalPointer"},
                {82,"glOrthof"},{90,"glPopMatrix"},{91,"glPushMatrix"},
                {98,"glRotatef"},{105,"glScalef"},{106,"glScissor"},
                {107,"glShadeModel"},{108,"glStencilFunc"},{112,"glTexCoordPointer"},
                {114,"glTexEnvf"},{119,"glTexImage2D"},{124,"glTexParameterf"},
                {125,"glTexParameteri"},{126,"glTexSubImage2D"},
                {127,"glTranslatef"},{128,"glVertexPointer"},
                {130,"glViewport"},{131,"glPointSize"},
                {141,"glDrawElements"},{149,"glTexEnvi"},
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

uint32_t PELoader::getEntryPoint() const {
    if (modules_.empty()) return 0;
    auto& mod = modules_[0];
    uint32_t ep_va = mod.base_va + mod.entry_point;
    // Check if entry point code looks like ARM or Thumb
    uint8_t* ep = emu_.getMemPtr(ep_va);
    if (!ep) return ep_va | 1; // default Thumb
    bool arm_mode = (ep[3] & 0xF0) == 0xE0;
    return ep_va | (arm_mode ? 0 : 1);
}

uint32_t PELoader::getImageBase() const {
    if (modules_.empty()) return 0;
    return modules_[0].base_va;
}

uint32_t PELoader::getImageSize() const {
    if (modules_.empty()) return 0;
    return modules_[0].size;
}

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
