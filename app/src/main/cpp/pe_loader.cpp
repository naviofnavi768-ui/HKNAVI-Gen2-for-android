#include "pe_loader.h"
#include <android/log.h>
#include <sys/mman.h>
#include <cstring>
#include <fstream>
#include <algorithm>

#define TAG "PELoader"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

static const uint32_t THUNK_POOL_SIZE = 64 * 1024; // 64KB for API thunks

PELoader::PELoader() : thunk_pool_(nullptr), thunk_offset_(0) {
    thunk_pool_ = (uint8_t*)mmap(nullptr, THUNK_POOL_SIZE,
        PROT_READ | PROT_WRITE | PROT_EXEC,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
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

    // Allocate memory for the image
    mod.base = (uint8_t*)mmap(nullptr, mod.size,
        PROT_READ | PROT_WRITE | PROT_EXEC,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (mod.base == MAP_FAILED) {
        LOGE("mmap failed for %u bytes", mod.size);
        return false;
    }

    memset(mod.base, 0, mod.size);

    // Copy headers
    memcpy(mod.base, file_data, std::min((uint32_t)opt->SizeOfHeaders, (uint32_t)file_size));

    // Map sections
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
        LOGI("  Import: %s", dll_name);

        uint32_t* thunk = (uint32_t*)(mod.base + imp->FirstThunk);
        uint32_t* orig = imp->OriginalFirstThunk ?
            (uint32_t*)(mod.base + imp->OriginalFirstThunk) : thunk;

        while (*orig != 0) {
            const char* func_name = nullptr;
            uint16_t ordinal = 0;

            if (*orig & 0x80000000) {
                ordinal = *orig & 0xFFFF;
            } else {
                func_name = (const char*)(mod.base + *orig + 2); // skip hint
            }

            uint32_t addr = 0;
            if (func_name) {
                addr = resolveApiAddress(dll_name, func_name);
            }

            if (addr == 0) {
                // Create stub that logs and returns 0
                addr = (uint32_t)(uintptr_t)(thunk_pool_ + thunk_offset_);
                // ARM Thumb: MOV R0, #0; BX LR
                thunk_pool_[thunk_offset_++] = 0x00;
                thunk_pool_[thunk_offset_++] = 0x20; // MOV R0, #0
                thunk_pool_[thunk_offset_++] = 0x70;
                thunk_pool_[thunk_offset_++] = 0x47; // BX LR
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
            // Create a thunk that calls our handler
            std::string key = dll_lower + "!" + func;
            auto kit = api_thunks_.find(key);
            if (kit != api_thunks_.end()) {
                return kit->second;
            }

            uint32_t addr = (uint32_t)(uintptr_t)(thunk_pool_ + thunk_offset_);
            // For now, return stub address - real implementation needs
            // ARM trampoline to native callback
            thunk_pool_[thunk_offset_++] = 0x00;
            thunk_pool_[thunk_offset_++] = 0x20;
            thunk_pool_[thunk_offset_++] = 0x70;
            thunk_pool_[thunk_offset_++] = 0x47;
            addr |= 1;

            api_thunks_[key] = addr;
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
