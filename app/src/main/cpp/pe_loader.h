#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <functional>

// PE format structures for WinCE ARM binaries
#pragma pack(push, 1)

struct DOS_HEADER {
    uint16_t e_magic;    // 'MZ'
    uint8_t  pad[58];
    uint32_t e_lfanew;   // offset to PE header
};

struct PE_FILE_HEADER {
    uint32_t Signature;  // 'PE\0\0'
    uint16_t Machine;    // 0x01c2 = ARM Thumb
    uint16_t NumberOfSections;
    uint32_t TimeDateStamp;
    uint32_t PointerToSymbolTable;
    uint32_t NumberOfSymbols;
    uint16_t SizeOfOptionalHeader;
    uint16_t Characteristics;
};

struct PE_OPTIONAL_HEADER32 {
    uint16_t Magic;              // 0x010B = PE32
    uint8_t  MajorLinkerVersion;
    uint8_t  MinorLinkerVersion;
    uint32_t SizeOfCode;
    uint32_t SizeOfInitializedData;
    uint32_t SizeOfUninitializedData;
    uint32_t AddressOfEntryPoint;
    uint32_t BaseOfCode;
    uint32_t BaseOfData;
    uint32_t ImageBase;
    uint32_t SectionAlignment;
    uint32_t FileAlignment;
    uint16_t MajorOperatingSystemVersion;
    uint16_t MinorOperatingSystemVersion;
    uint16_t MajorImageVersion;
    uint16_t MinorImageVersion;
    uint16_t MajorSubsystemVersion;
    uint16_t MinorSubsystemVersion;
    uint32_t Win32VersionValue;
    uint32_t SizeOfImage;
    uint32_t SizeOfHeaders;
    uint32_t CheckSum;
    uint16_t Subsystem;
    uint16_t DllCharacteristics;
    uint32_t SizeOfStackReserve;
    uint32_t SizeOfStackCommit;
    uint32_t SizeOfHeapReserve;
    uint32_t SizeOfHeapCommit;
    uint32_t LoaderFlags;
    uint32_t NumberOfRvaAndSizes;
};

struct DATA_DIRECTORY {
    uint32_t VirtualAddress;
    uint32_t Size;
};

struct SECTION_HEADER {
    char     Name[8];
    uint32_t VirtualSize;
    uint32_t VirtualAddress;
    uint32_t SizeOfRawData;
    uint32_t PointerToRawData;
    uint32_t PointerToRelocations;
    uint32_t PointerToLinenumbers;
    uint16_t NumberOfRelocations;
    uint16_t NumberOfLinenumbers;
    uint32_t Characteristics;
};

struct IMPORT_DESCRIPTOR {
    uint32_t OriginalFirstThunk;
    uint32_t TimeDateStamp;
    uint32_t ForwarderChain;
    uint32_t Name;
    uint32_t FirstThunk;
};

struct BASE_RELOCATION {
    uint32_t VirtualAddress;
    uint32_t SizeOfBlock;
};

#pragma pack(pop)

using ApiFunction = std::function<uint32_t(uint32_t* args, int nargs)>;

static const int MAX_DISPATCH_SLOTS = 2048;

class DynarmicEmu;

class PELoader {
public:
    PELoader(DynarmicEmu& emu);
    ~PELoader();

    bool load(const std::string& path, const std::string& name = "");
    // Load a DLL found by its name in the search folders. Returns its base address, or 0.
    uint32_t loadDll(const std::string& name);
    // Use the file for this import instead of our own functions, where there is a file
    void useRealDll(const std::string& name);
    // Entry points of the DLLs loaded since the last call: base and address, in calling order
    std::vector<std::pair<uint32_t, uint32_t>> takeDllEntries() { return std::exchange(dll_entries_, {}); }
    // Address of a function a loaded DLL exports, by name or (with an empty name) ordinal, or 0
    uint32_t getExport(uint32_t module_base, const std::string& name, uint32_t ordinal) const;
    void registerApi(const std::string& dll, const std::string& func, ApiFunction handler);
    // Implement an API with ARM code executed by the guest itself
    void registerNative(const std::string& dll, const std::string& func, const std::vector<uint32_t>& code);

    // Log the next `calls` API calls made by the current thread, with arguments and callers
    void traceCalls(int calls);

    // Address guest code can call to reach an API, or 0
    uint32_t getApiAddress(const std::string& dll, const std::string& func) { return resolveApiAddress(dll, func); }

    uint32_t getEntryPoint() const;
    uint32_t getImageBase() const;
    uint32_t getImageSize() const;
    uint32_t getModuleBase(const std::string& name) const;
    void addDllSearchDir(const std::string& dir) { dll_dirs_.push_back(dir); }

private:
    struct LoadedModule {
        std::string name;
        uint32_t base_va;  // virtual address in emu memory
        uint32_t size;
        uint32_t entry_point; // RVA
        uint32_t image_base;  // original PE ImageBase
        bool is_dll;
    };

    const std::unordered_map<uint32_t, std::string>& ordinalNames(const std::string& dll_lower);
    std::vector<std::string> dll_dirs_;
    std::unordered_map<std::string, std::unordered_map<uint32_t, std::string>> ordinal_cache_;

    std::vector<std::string> real_dlls_;
    std::unordered_set<std::string> dll_tried_;
    std::vector<std::pair<uint32_t, uint32_t>> dll_entries_;
    std::string findDll(const std::string& name) const;
    const LoadedModule* exe() const;
    uint32_t entryAddress(const LoadedModule& mod) const;

    bool parseAndLoad(const uint8_t* file_data, size_t file_size, LoadedModule& mod);
    bool resolveImports(LoadedModule& mod);
    bool applyRelocations(LoadedModule& mod, uint32_t delta);
    uint32_t resolveApiAddress(const std::string& dll, const std::string& func);
    uint32_t generateThunk(int svc_num);

    DynarmicEmu& emu_;
    std::vector<LoadedModule> modules_;
    std::unordered_map<std::string, std::unordered_map<std::string, ApiFunction>> api_handlers_;
    std::unordered_map<std::string, uint32_t> api_thunks_;

    static constexpr uint32_t THUNK_BASE = 0x70000000;
    static constexpr uint32_t THUNK_REGION_SIZE = 64 * 1024;
    uint32_t thunk_offset_ = 0;
    int next_svc_ = 1; // SVC 0 reserved
    int trace_left_ = 0;
    uint32_t trace_tid_ = 0;
};
