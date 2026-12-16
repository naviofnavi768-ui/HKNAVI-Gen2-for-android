#include "pe_loader.h"
#include "coredll_ordinals.h"
#include <android/log.h>
#include <sys/mman.h>
#include <cstring>
#include <fstream>
#include <algorithm>
#include <iterator>

#define TAG "PELoader"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

static const uint32_t THUNK_POOL_SIZE = 64 * 1024;

// Global dispatch table
static ApiFunction g_dispatch_table[MAX_DISPATCH_SLOTS];
static const char* g_dispatch_names[MAX_DISPATCH_SLOTS];

// C dispatch function called from the in-pool ARM Thumb dispatcher
extern "C" __attribute__((used))
uint32_t wince_api_dispatch(uint32_t slot, uint32_t* args) {
    if (slot < MAX_DISPATCH_SLOTS && g_dispatch_table[slot]) {
        static int call_count = 0;
        static bool slot_seen[MAX_DISPATCH_SLOTS] = {};
        call_count++;
        if (!slot_seen[slot]) {
            slot_seen[slot] = true;
            LOGI("FIRST CALL slot %u: %s (at total=%d)", slot,
                 g_dispatch_names[slot] ? g_dispatch_names[slot] : "?", call_count);
        }
        if (call_count <= 100 || (call_count % 50000) == 0) {
            LOGI("API call slot %u: %s (total=%d)", slot,
                 g_dispatch_names[slot] ? g_dispatch_names[slot] : "?", call_count);
        }
        return g_dispatch_table[slot](args, 8);
    }
    LOGW("Unhandled API slot %u (%s)", slot,
         (slot < MAX_DISPATCH_SLOTS && g_dispatch_names[slot]) ? g_dispatch_names[slot] : "?");
    return 0;
}

// Encode Thumb-2 MOVW Rd, #imm16
static void encode_movw(uint8_t* p, int rd, uint16_t imm16) {
    uint32_t imm4 = (imm16 >> 12) & 0xF;
    uint32_t i    = (imm16 >> 11) & 1;
    uint32_t imm3 = (imm16 >> 8)  & 7;
    uint32_t imm8 = imm16 & 0xFF;
    uint16_t hw1 = 0xF240 | (i << 10) | imm4;
    uint16_t hw2 = (imm3 << 12) | (rd << 8) | imm8;
    p[0] = hw1 & 0xFF; p[1] = hw1 >> 8;
    p[2] = hw2 & 0xFF; p[3] = hw2 >> 8;
}

// Encode Thumb-2 B.W (unconditional branch, ±16MB range)
static void encode_branch(uint8_t* p, int32_t offset) {
    uint32_t S = (offset >> 24) & 1;
    uint32_t I1 = (offset >> 23) & 1;
    uint32_t I2 = (offset >> 22) & 1;
    uint32_t imm10 = (offset >> 12) & 0x3FF;
    uint32_t imm11 = (offset >> 1) & 0x7FF;
    uint32_t J1 = ((~(I1 ^ S)) & 1);
    uint32_t J2 = ((~(I2 ^ S)) & 1);
    uint16_t hw1 = 0xF000 | (S << 10) | imm10;
    uint16_t hw2 = 0x9000 | (J1 << 13) | (J2 << 11) | imm11;
    p[0] = hw1 & 0xFF; p[1] = hw1 >> 8;
    p[2] = hw2 & 0xFF; p[3] = hw2 >> 8;
}

// Emit 16-bit Thumb instruction
static void emit16(uint8_t* p, uint16_t insn) {
    p[0] = insn & 0xFF;
    p[1] = insn >> 8;
}

PELoader::PELoader() : thunk_pool_(nullptr), thunk_offset_(0), next_slot_(0) {
    thunk_pool_ = (uint8_t*)mmap(nullptr, THUNK_POOL_SIZE,
        PROT_READ | PROT_WRITE | PROT_EXEC,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (thunk_pool_ == MAP_FAILED) {
        LOGE("Failed to mmap thunk pool!");
        thunk_pool_ = nullptr;
        return;
    }

    memset(g_dispatch_table, 0, sizeof(g_dispatch_table));
    memset(g_dispatch_names, 0, sizeof(g_dispatch_names));

#if defined(__arm__) || defined(__ARM_ARCH)
    // Emit the dispatcher at the start of the thunk pool.
    // This code is called with R12=slot, R0-R3=WinCE API args, LR=return addr.
    // It builds an args[8] array and calls wince_api_dispatch(slot, args).
    uint8_t* d = thunk_pool_;
    int off = 0;

    emit16(d + off, 0xB530); off += 2; // PUSH {R4, R5, LR}
    emit16(d + off, 0xB088); off += 2; // SUB SP, #32
    emit16(d + off, 0x9000); off += 2; // STR R0, [SP, #0]
    emit16(d + off, 0x9101); off += 2; // STR R1, [SP, #4]
    emit16(d + off, 0x9202); off += 2; // STR R2, [SP, #8]
    emit16(d + off, 0x9303); off += 2; // STR R3, [SP, #12]
    // Copy 4 stack args: saved frame is 32 + 12 = 44 above SP
    emit16(d + off, 0x9C0B); off += 2; // LDR R4, [SP, #44]
    emit16(d + off, 0x9404); off += 2; // STR R4, [SP, #16]
    emit16(d + off, 0x9C0C); off += 2; // LDR R4, [SP, #48]
    emit16(d + off, 0x9405); off += 2; // STR R4, [SP, #20]
    emit16(d + off, 0x9C0D); off += 2; // LDR R4, [SP, #52]
    emit16(d + off, 0x9406); off += 2; // STR R4, [SP, #24]
    emit16(d + off, 0x9C0E); off += 2; // LDR R4, [SP, #56]
    emit16(d + off, 0x9407); off += 2; // STR R4, [SP, #28]
    emit16(d + off, 0x4660); off += 2; // MOV R0, R12 (slot)
    emit16(d + off, 0x4669); off += 2; // MOV R1, SP  (args)
    // LDR R4, [PC, #N] to load wince_api_dispatch address
    // This instruction is at offset 'off'. PC = pool + off + 4.
    // Align(PC, 4) depends on 'off'. Let's compute:
    // After this instruction: BLX R4 (2 bytes), ADD SP (2 bytes), POP (2 bytes)
    // Then literal. That's 6 more bytes of code after LDR.
    // Literal will be at off + 2 + 6 = off + 8 (need alignment)
    // Let's place: LDR R4, BLX R4, ADD SP, POP {..}, [padding], .word
    int ldr_off = off;
    emit16(d + off, 0x0000); off += 2; // placeholder LDR R4, [PC, #N]
    emit16(d + off, 0x47A0); off += 2; // BLX R4
    emit16(d + off, 0x9901); off += 2; // LDR R1, [SP, #4] — restore R1 from args[1] for double returns
    emit16(d + off, 0xB008); off += 2; // ADD SP, #32
    emit16(d + off, 0xBD30); off += 2; // POP {R4, R5, PC}
    // Align to 4 bytes for literal
    if (off & 3) { emit16(d + off, 0xBF00); off += 2; } // NOP if needed
    int literal_off = off;
    // Store wince_api_dispatch address
    uint32_t dispatch_addr = (uint32_t)(uintptr_t)&wince_api_dispatch;
    memcpy(d + literal_off, &dispatch_addr, 4);
    off += 4;

    // Now fix up the LDR R4, [PC, #imm] instruction
    // LDR R4, [PC, #imm8*4]: encoding 0x4C00 | imm8
    // At ldr_off: PC = pool + ldr_off + 4, Align(PC, 4)
    uint32_t pc_val = (uint32_t)(uintptr_t)(d + ldr_off + 4);
    uint32_t pc_aligned = pc_val & ~3u;
    uint32_t target = (uint32_t)(uintptr_t)(d + literal_off);
    uint32_t imm_bytes = target - pc_aligned;
    uint32_t imm8 = imm_bytes / 4;
    emit16(d + ldr_off, 0x4C00 | (imm8 & 0xFF)); // LDR R4, [PC, #imm8*4]

    LOGI("Dispatcher emitted: %d bytes at %p, literal at +%d (dispatch func=%p)",
         off, d, literal_off, (void*)dispatch_addr);

    thunk_offset_ = off;
#endif
}

PELoader::~PELoader() {
    for (auto& mod : modules_) {
        if (mod.base) {
            munmap(mod.base, mod.size);
        }
    }
    if (thunk_pool_) {
        munmap(thunk_pool_, THUNK_POOL_SIZE);
    }
}

uint32_t PELoader::generateThunk(int slot) {
#if defined(__arm__) || defined(__ARM_ARCH)
    // Align to 4 bytes
    thunk_offset_ = (thunk_offset_ + 3) & ~3;
    uint8_t* code = thunk_pool_ + thunk_offset_;
    uint32_t addr = (uint32_t)(uintptr_t)code;

    // MOVW R12, #slot (4 bytes, Thumb-2)
    encode_movw(code, 12, (uint16_t)slot);

    // B.W to dispatcher at start of pool (4 bytes, Thumb-2)
    // offset = target - (source + 4)
    // source = addr + 4 (the B.W instruction address)
    uint32_t dispatcher_start = (uint32_t)(uintptr_t)thunk_pool_;
    int32_t branch_offset = (int32_t)(dispatcher_start - (addr + 4 + 4));
    encode_branch(code + 4, branch_offset);

    thunk_offset_ += 8;

    LOGI("Thunk slot %d at %p → dispatcher, branch offset %d", slot, code, branch_offset);
    return addr | 1; // Thumb bit
#else
    thunk_offset_ = (thunk_offset_ + 3) & ~3;
    uint8_t* code = thunk_pool_ + thunk_offset_;
    uint32_t addr = (uint32_t)(uintptr_t)code;
    // x86 stub: return 0 (can't execute ARM code)
    thunk_offset_ += 4;
    return addr;
#endif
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

    if (!mapSections(file_data.data(), file_size, mod)) {
        return false;
    }

    uint32_t delta = (uint32_t)(uintptr_t)mod.base - mod.image_base;
    if (delta != 0) {
        LOGI("Applying relocations: delta=0x%08X", delta);
        applyRelocations(mod, delta);
    }

    resolveImports(mod);

    // Log entry point info
    uint8_t* ep = mod.base + mod.entry_point;
    LOGI("Loaded %s: base=%p size=%u entry=+0x%X (abs=%p)",
         mod.name.c_str(), mod.base, mod.size, mod.entry_point, ep);
    LOGI("Entry bytes: %02X %02X %02X %02X %02X %02X %02X %02X",
         ep[0], ep[1], ep[2], ep[3], ep[4], ep[5], ep[6], ep[7]);
    LOGI("Thunk pool: %p - %p (used %u bytes, %d slots)",
         thunk_pool_, thunk_pool_ + THUNK_POOL_SIZE, thunk_offset_, next_slot_);

    modules_.push_back(mod);
    return true;
}

bool PELoader::loadDll(const std::string& path, const std::string& name) {
    if (getModule(name)) return true;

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

    if (!mapSections(file_data.data(), file_size, mod)) {
        return false;
    }

    uint32_t delta = (uint32_t)(uintptr_t)mod.base - mod.image_base;
    if (delta != 0) {
        applyRelocations(mod, delta);
    }

    resolveImports(mod);
    modules_.push_back(mod);
    LOGI("Loaded DLL %s at %p", name.c_str(), mod.base);
    return true;
}

bool PELoader::mapSections(const uint8_t* file_data, size_t file_size, LoadedModule& mod) {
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

    auto* opt = (const PE_OPTIONAL_HEADER32*)((uint8_t*)pe + sizeof(PE_FILE_HEADER));
    mod.image_base = opt->ImageBase;
    mod.size = opt->SizeOfImage;
    mod.entry_point = opt->AddressOfEntryPoint;

    LOGI("PE ImageBase=0x%08X, SizeOfImage=0x%X, EntryPoint=0x%X",
         mod.image_base, mod.size, mod.entry_point);

    mod.base = (uint8_t*)mmap(nullptr, mod.size,
        PROT_READ | PROT_WRITE | PROT_EXEC,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (mod.base == MAP_FAILED) {
        LOGE("mmap failed for %u bytes", mod.size);
        return false;
    }

    memset(mod.base, 0, mod.size);
    memcpy(mod.base, file_data, std::min((uint32_t)opt->SizeOfHeaders, (uint32_t)file_size));

    auto* sections = (const SECTION_HEADER*)((uint8_t*)opt + pe->SizeOfOptionalHeader);
    for (int i = 0; i < pe->NumberOfSections; i++) {
        auto& sec = sections[i];
        if (sec.SizeOfRawData > 0 && sec.PointerToRawData + sec.SizeOfRawData <= file_size) {
            memcpy(mod.base + sec.VirtualAddress,
                   file_data + sec.PointerToRawData,
                   std::min(sec.SizeOfRawData, sec.VirtualSize));
        }
        LOGI("  Section %.8s: VA=0x%08X VSize=0x%X RawSize=0x%X",
             sec.Name, sec.VirtualAddress, sec.VirtualSize, sec.SizeOfRawData);
    }

    return true;
}

bool PELoader::resolveImports(LoadedModule& mod) {
    auto* dos = (const DOS_HEADER*)mod.base;
    auto* pe = (const PE_FILE_HEADER*)(mod.base + dos->e_lfanew);
    auto* opt = (const PE_OPTIONAL_HEADER32*)((uint8_t*)pe + sizeof(PE_FILE_HEADER));

    if (opt->NumberOfRvaAndSizes < 2) return true;

    auto* dirs = (const DATA_DIRECTORY*)((uint8_t*)opt + offsetof(PE_OPTIONAL_HEADER32, NumberOfRvaAndSizes) + 4);
    if (dirs[1].VirtualAddress == 0) return true;

    auto* imp = (IMPORT_DESCRIPTOR*)(mod.base + dirs[1].VirtualAddress);
    int resolved = 0, unresolved = 0;

    while (imp->Name != 0) {
        const char* dll_name = (const char*)(mod.base + imp->Name);
        LOGI("  Import DLL: %s", dll_name);

        uint32_t* thunk = (uint32_t*)(mod.base + imp->FirstThunk);
        uint32_t* orig = imp->OriginalFirstThunk ?
            (uint32_t*)(mod.base + imp->OriginalFirstThunk) : thunk;

        while (*orig != 0) {
            const char* func_name = nullptr;
            uint16_t ordinal = 0;

            if (*orig & 0x80000000) {
                ordinal = *orig & 0xFFFF;
            } else {
                func_name = (const char*)(mod.base + *orig + 2);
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
                // Stub: return 0
                thunk_offset_ = (thunk_offset_ + 3) & ~3;
                addr = (uint32_t)(uintptr_t)(thunk_pool_ + thunk_offset_);
#if defined(__arm__) || defined(__ARM_ARCH)
                // ARM Thumb: MOV R0, #0; BX LR
                emit16(thunk_pool_ + thunk_offset_, 0x2000); thunk_offset_ += 2;
                emit16(thunk_pool_ + thunk_offset_, 0x4770); thunk_offset_ += 2;
#else
                thunk_offset_ += 4;
#endif
                addr |= 1;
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
    auto* dos = (const DOS_HEADER*)mod.base;
    auto* pe = (const PE_FILE_HEADER*)(mod.base + dos->e_lfanew);
    auto* opt = (const PE_OPTIONAL_HEADER32*)((uint8_t*)pe + sizeof(PE_FILE_HEADER));

    if (opt->NumberOfRvaAndSizes < 6) return true;

    auto* dirs = (const DATA_DIRECTORY*)((uint8_t*)opt + offsetof(PE_OPTIONAL_HEADER32, NumberOfRvaAndSizes) + 4);
    if (dirs[5].VirtualAddress == 0) return true;

    uint8_t* reloc = mod.base + dirs[5].VirtualAddress;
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
                uint32_t* target = (uint32_t*)(mod.base + block->VirtualAddress + offset);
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
            if (kit != api_thunks_.end()) {
                return kit->second;
            }

            if (next_slot_ >= MAX_DISPATCH_SLOTS) {
                LOGE("Dispatch table full!");
                return 0;
            }

            int slot = next_slot_++;
            g_dispatch_table[slot] = fit->second;
            static std::vector<std::string> name_storage;
            name_storage.push_back(key);
            g_dispatch_names[slot] = name_storage.back().c_str();

            uint32_t addr = generateThunk(slot);
            api_thunks_[key] = addr;
            return addr;
        }
    }
    return 0;
}

// WinCE COREDLL imports are by ordinal only; read the real DLL's export
// table from the firmware files to learn each ordinal's name.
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
            // WinCE OpenGL ES 1.1 ordinal table (from Windows CE 6.0 libGLES_CM.dll)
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
                // EGL functions in WinCE libGLES_CM.dll
                {200,"eglGetDisplay"},{201,"eglInitialize"},{202,"eglTerminate"},
                {203,"eglQueryString"},{204,"eglGetConfigs"},{205,"eglChooseConfig"},
                {206,"eglGetConfigAttrib"},{207,"eglCreateWindowSurface"},
                {208,"eglCreatePbufferSurface"},{209,"eglCreatePixmapSurface"},
                {210,"eglDestroySurface"},{211,"eglCreateContext"},
                {212,"eglDestroyContext"},{213,"eglMakeCurrent"},
                {214,"eglSwapBuffers"},{215,"eglGetError"},
                {216,"eglGetCurrentDisplay"},{217,"eglGetCurrentSurface"},
                {218,"eglSwapInterval"},{219,"eglWaitGL"},
                {220,"eglCopyBuffers"},{221,"eglGetProcAddress"},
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
    uint32_t base = ed[4], nnames = ed[6];
    int64_t no = rva2off(ed[8]), oo = rva2off(ed[9]);
    if (no < 0 || oo < 0) return out;
    for (uint32_t i = 0; i < nnames; i++) {
        uint32_t nrva = ((const uint32_t*)(f.data() + no))[i];
        uint16_t idx = ((const uint16_t*)(f.data() + oo))[i];
        int64_t so = rva2off(nrva);
        if (so < 0) continue;
        out[idx + base] = (const char*)(f.data() + so);
    }
    LOGI("Read %zu export names from %s", out.size(), found.c_str());
    return out;
}

uint32_t PELoader::getEntryPoint() const {
    if (modules_.empty()) return 0;
    uint8_t* ep = modules_[0].base + modules_[0].entry_point;
    // ARM-mode prologues are 32-bit words with condition AL (top nibble E).
    bool arm_mode = (ep[3] & 0xF0) == 0xE0;
    return (uint32_t)(uintptr_t)ep | (arm_mode ? 0 : 1);
}

uint8_t* PELoader::getImageBase() const {
    if (modules_.empty()) return nullptr;
    return modules_[0].base;
}

uint32_t PELoader::getImageSize() const {
    if (modules_.empty()) return 0;
    return modules_[0].size;
}

LoadedModule* PELoader::getModule(const std::string& name) {
    std::string name_lower = name;
    std::transform(name_lower.begin(), name_lower.end(), name_lower.begin(), ::tolower);
    for (auto& mod : modules_) {
        std::string mod_lower = mod.name;
        std::transform(mod_lower.begin(), mod_lower.end(), mod_lower.begin(), ::tolower);
        if (mod_lower == name_lower) return &mod;
    }
    return nullptr;
}
