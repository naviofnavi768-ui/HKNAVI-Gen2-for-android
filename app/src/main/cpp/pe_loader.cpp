#include "pe_loader.h"
#include <android/log.h>
#include <sys/mman.h>
#include <cstring>
#include <fstream>
#include <algorithm>

#define TAG "PELoader"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

static const uint32_t THUNK_POOL_SIZE = 64 * 1024;

// Global dispatch table - accessed from assembly dispatcher
static ApiFunction g_dispatch_table[MAX_DISPATCH_SLOTS];
static const char* g_dispatch_names[MAX_DISPATCH_SLOTS];

// C dispatch function called from ARM Thumb trampoline
extern "C" __attribute__((used))
uint32_t wince_api_dispatch(uint32_t slot, uint32_t* args) {
    if (slot < MAX_DISPATCH_SLOTS && g_dispatch_table[slot]) {
        return g_dispatch_table[slot](args, 8);
    }
    LOGW("Unhandled API slot %u (%s)", slot,
         (slot < MAX_DISPATCH_SLOTS && g_dispatch_names[slot]) ? g_dispatch_names[slot] : "?");
    return 0;
}

#if defined(__arm__) || defined(__ARM_ARCH)
// ARM Thumb-2 dispatcher: entered via thunk with R12=slot, R0-R3=API args, LR=return
// Builds args array on stack and calls wince_api_dispatch(slot, args)
__attribute__((naked, used))
static void wince_thumb_dispatcher() {
    asm volatile(
        ".thumb\n"
        ".thumb_func\n"
        // Save callee-saved regs and LR
        "push {r4, r5, lr}\n"
        // Allocate 32 bytes for args[0..7]
        "sub sp, #32\n"
        // Store register args
        "str r0, [sp, #0]\n"
        "str r1, [sp, #4]\n"
        "str r2, [sp, #8]\n"
        "str r3, [sp, #12]\n"
        // Copy 4 stack args from caller's frame
        // Stack layout: 32(args) + 12(saved r4,r5,lr) = 44 bytes above original SP
        "ldr r4, [sp, #44]\n"
        "str r4, [sp, #16]\n"
        "ldr r4, [sp, #48]\n"
        "str r4, [sp, #20]\n"
        "ldr r4, [sp, #52]\n"
        "str r4, [sp, #24]\n"
        "ldr r4, [sp, #56]\n"
        "str r4, [sp, #28]\n"
        // Call wince_api_dispatch(slot=r12, args=sp)
        "mov r0, r12\n"
        "mov r1, sp\n"
        "bl wince_api_dispatch\n"
        // Cleanup and return (result in r0)
        "add sp, #32\n"
        "pop {r4, r5, pc}\n"
    );
}
#endif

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

PELoader::PELoader() : thunk_pool_(nullptr), thunk_offset_(0), next_slot_(0) {
    thunk_pool_ = (uint8_t*)mmap(nullptr, THUNK_POOL_SIZE,
        PROT_READ | PROT_WRITE | PROT_EXEC,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(g_dispatch_table, 0, sizeof(g_dispatch_table));
    memset(g_dispatch_names, 0, sizeof(g_dispatch_names));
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

// Generate a 12-byte ARM Thumb thunk that:
// 1. Loads slot index into R12
// 2. Jumps to the dispatcher (preserving LR for return)
uint32_t PELoader::generateThunk(int slot) {
#if defined(__arm__) || defined(__ARM_ARCH)
    // Align to 4 bytes
    thunk_offset_ = (thunk_offset_ + 3) & ~3;
    uint8_t* code = thunk_pool_ + thunk_offset_;
    uint32_t addr = (uint32_t)(uintptr_t)code;

    // MOVW R12, #slot (Thumb-2, 4 bytes)
    encode_movw(code, 12, (uint16_t)slot);

    // LDR.W PC, [PC, #0] (Thumb-2, 4 bytes)
    // At offset 4: PC = addr+4+4 = addr+8, Align(addr+8,4) = addr+8
    // Loads from addr+8+0 = addr+8, which is the literal at offset 8
    code[4] = 0xDF; code[5] = 0xF8; // F8DF = LDR.W prefix with PC base
    code[6] = 0x00; code[7] = 0xF0; // F000 = Rt=PC(0xF), imm12=0

    // Literal: dispatcher address (with Thumb bit set)
    uint32_t disp_addr = (uint32_t)(uintptr_t)&wince_thumb_dispatcher;
    disp_addr |= 1; // ensure Thumb bit
    memcpy(code + 8, &disp_addr, 4);

    thunk_offset_ += 12;
    return addr | 1; // Thumb bit
#else
    // Non-ARM: return stub that returns 0
    uint8_t* code = thunk_pool_ + thunk_offset_;
    uint32_t addr = (uint32_t)(uintptr_t)code;
    code[0] = 0x00; code[1] = 0x00; // placeholder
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
        applyRelocations(mod, delta);
    }

    resolveImports(mod);

    modules_.push_back(mod);
    LOGI("Loaded %s at %p, entry=0x%08X, size=%u",
         mod.name.c_str(), mod.base, mod.entry_point, mod.size);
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

    auto* opt = (const PE_OPTIONAL_HEADER32*)((uint8_t*)pe + sizeof(PE_FILE_HEADER));
    mod.image_base = opt->ImageBase;
    mod.size = opt->SizeOfImage;
    mod.entry_point = opt->AddressOfEntryPoint;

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
        LOGI("  Section %.8s: VA=0x%08X Size=0x%X", sec.Name, sec.VirtualAddress, sec.VirtualSize);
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

            uint32_t addr = 0;
            if (func_name) {
                addr = resolveApiAddress(dll_name, func_name);
                if (addr == 0) {
                    LOGW("  Unresolved: %s!%s → stub(ret 0)", dll_name, func_name);
                }
            } else {
                LOGW("  Unresolved ordinal: %s!#%u → stub(ret 0)", dll_name, ordinal);
            }

            if (addr == 0) {
                // Fallback: generate stub that returns 0
                thunk_offset_ = (thunk_offset_ + 3) & ~3;
                addr = (uint32_t)(uintptr_t)(thunk_pool_ + thunk_offset_);
#if defined(__arm__) || defined(__ARM_ARCH)
                // ARM Thumb: MOV R0, #0; BX LR
                thunk_pool_[thunk_offset_++] = 0x00;
                thunk_pool_[thunk_offset_++] = 0x20;
                thunk_pool_[thunk_offset_++] = 0x70;
                thunk_pool_[thunk_offset_++] = 0x47;
#endif
                addr |= 1; // Thumb bit
            }

            *thunk = addr;
            thunk++;
            orig++;
        }
        imp++;
    }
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

    while (reloc < reloc_end) {
        auto* block = (BASE_RELOCATION*)reloc;
        if (block->SizeOfBlock == 0) break;

        uint16_t* entries = (uint16_t*)(reloc + sizeof(BASE_RELOCATION));
        int count = (block->SizeOfBlock - sizeof(BASE_RELOCATION)) / 2;

        for (int i = 0; i < count; i++) {
            uint16_t type = entries[i] >> 12;
            uint16_t offset = entries[i] & 0xFFF;

            if (type == 3) { // IMAGE_REL_BASED_HIGHLOW
                uint32_t* target = (uint32_t*)(mod.base + block->VirtualAddress + offset);
                *target += delta;
            }
        }
        reloc += block->SizeOfBlock;
    }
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
            // Store name for debug logging (static string from PE, lives as long as module)
            static std::vector<std::string> name_storage;
            name_storage.push_back(key);
            g_dispatch_names[slot] = name_storage.back().c_str();

            uint32_t addr = generateThunk(slot);
            api_thunks_[key] = addr;
            LOGI("  Resolved: %s → slot %d @ 0x%08X", key.c_str(), slot, addr);
            return addr;
        }
    }
    return 0;
}

uint32_t PELoader::getEntryPoint() const {
    if (modules_.empty()) return 0;
    return (uint32_t)(uintptr_t)(modules_[0].base + modules_[0].entry_point) | 1;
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
