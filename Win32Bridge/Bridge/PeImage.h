#pragma once

#include <windows.h>

#include <string>
#include <vector>

namespace Win32Bridge
{
namespace Bridge
{
    // Fields shared by the file inspector, materializer and resource reader.
    // Never overlay a PE32 optional header with the host's PE32+ layout.
    struct PeOptionalFields
    {
        WORD Magic = 0, Subsystem = 0;
        DWORD SizeOfImage = 0, SizeOfHeaders = 0, AddressOfEntryPoint = 0;
        DWORD SectionAlignment = 0, FileAlignment = 0, NumberOfRvaAndSizes = 0;
        ULONGLONG ImageBase = 0;
        IMAGE_DATA_DIRECTORY DataDirectory[IMAGE_NUMBEROF_DIRECTORY_ENTRIES]{};
    };

    bool ReadPeOptionalFields(const BYTE* bytes, size_t size, size_t offset,
        const IMAGE_FILE_HEADER& file, PeOptionalFields& result);

    struct ImportedSymbol
    {
        std::wstring library;
        std::wstring name;
        WORD ordinal = 0;
        bool importedByOrdinal = false;
        bool delayLoaded = false;
        DWORD iatRva = 0;
    };

    struct ExportedSymbol
    {
        std::wstring name;
        DWORD ordinal = 0;
        DWORD rva = 0;
        // Forwarded exports are represented explicitly rather than treated as
        // executable RVAs. The module loader can resolve them later.
        std::wstring forwarder;
    };

    struct PeImageInfo
    {
        bool valid = false;
        std::wstring error;
        WORD machine = 0;
        WORD characteristics = 0;
        WORD subsystem = 0;
        DWORD entryPointRva = 0;
        IMAGE_DATA_DIRECTORY tlsDirectory{};
        std::vector<ImportedSymbol> imports;
        std::vector<ExportedSymbol> exports;
    };

    // Reads metadata only. It never maps the image or executes guest code.
    class PeImage final
    {
    public:
        static bool Inspect(const BYTE* bytes, size_t byteCount, PeImageInfo* result);
    };
}
}
