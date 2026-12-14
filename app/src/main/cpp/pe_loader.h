#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>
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

struct LoadedModule {
    std::string name;
    uint8_t* base;
    uint32_t size;
    uint32_t entry_point;
    uint32_t image_base;
    bool is_dll;
};

static const int MAX_DISPATCH_SLOTS = 1024;

class PELoader {
public:
    PELoader();
    ~PELoader();

    bool load(const std::string& path, const std::string& name = "");
    bool loadDll(const std::string& path, const std::string& name);
    void registerApi(const std::string& dll, const std::string& func, ApiFunction handler);
    uint32_t getEntryPoint() const;
    uint8_t* getImageBase() const;
    uint32_t getImageSize() const;
    LoadedModule* getModule(const std::string& name);
    void addDllSearchDir(const std::string& dir) { dll_dirs_.push_back(dir); }

private:
    const std::unordered_map<uint32_t, std::string>& ordinalNames(const std::string& dll_lower);
    std::vector<std::string> dll_dirs_;
    std::unordered_map<std::string, std::unordered_map<uint32_t, std::string>> ordinal_cache_;
    bool mapSections(const uint8_t* file_data, size_t file_size, LoadedModule& mod);
    bool resolveImports(LoadedModule& mod);
    bool applyRelocations(LoadedModule& mod, uint32_t delta);
    uint32_t resolveApiAddress(const std::string& dll, const std::string& func);
    uint32_t generateThunk(int slot);

    std::vector<LoadedModule> modules_;
    std::unordered_map<std::string, std::unordered_map<std::string, ApiFunction>> api_handlers_;
    std::unordered_map<std::string, uint32_t> api_thunks_;
    uint8_t* thunk_pool_;
    uint32_t thunk_offset_;

    int next_slot_;
};
