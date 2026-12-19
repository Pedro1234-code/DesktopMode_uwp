#include "Bridge\\PeImage.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

using namespace Win32Bridge::Bridge;

namespace
{
    template<class Header>
    bool DecodeOptional(const BYTE* bytes, size_t size, WORD magic, PeOptionalFields& result)
    {
        const size_t fixed = offsetof(Header, DataDirectory);
        if (size < fixed) return false;
        Header header{};
        memcpy(&header, bytes, (std::min)(size, sizeof(header)));
        if (header.Magic != magic || header.NumberOfRvaAndSizes > (size - fixed) / sizeof(IMAGE_DATA_DIRECTORY))
            return false;
        result.Magic = magic;
        result.Subsystem = header.Subsystem;
        result.SizeOfImage = header.SizeOfImage;
        result.SizeOfHeaders = header.SizeOfHeaders;
        result.AddressOfEntryPoint = header.AddressOfEntryPoint;
        result.SectionAlignment = header.SectionAlignment;
        result.FileAlignment = header.FileAlignment;
        result.ImageBase = header.ImageBase;
        result.NumberOfRvaAndSizes = (std::min<DWORD>)(header.NumberOfRvaAndSizes, IMAGE_NUMBEROF_DIRECTORY_ENTRIES);
        memcpy(result.DataDirectory, header.DataDirectory, result.NumberOfRvaAndSizes * sizeof(IMAGE_DATA_DIRECTORY));
        return true;
    }
}

bool Win32Bridge::Bridge::ReadPeOptionalFields(const BYTE* bytes, size_t size, size_t offset,
    const IMAGE_FILE_HEADER& file, PeOptionalFields& result)
{
    result = {};
    if (!bytes || offset > size || file.SizeOfOptionalHeader > size - offset) return false;
    if (file.Machine == IMAGE_FILE_MACHINE_I386)
        return DecodeOptional<IMAGE_OPTIONAL_HEADER32>(bytes + offset, file.SizeOfOptionalHeader,
            IMAGE_NT_OPTIONAL_HDR32_MAGIC, result);
    return file.Machine == IMAGE_FILE_MACHINE_AMD64 &&
        DecodeOptional<IMAGE_OPTIONAL_HEADER64>(bytes + offset, file.SizeOfOptionalHeader,
            IMAGE_NT_OPTIONAL_HDR64_MAGIC, result);
}

namespace
{
    class ImageReader final
    {
    public:
        ImageReader(const BYTE* bytes, size_t count) : m_bytes(bytes), m_count(count) {}

        template <typename T>
        bool Read(size_t offset, T* value) const
        {
            if (!value || !Contains(offset, sizeof(T)))
            {
                return false;
            }

            memcpy(value, m_bytes + offset, sizeof(T));
            return true;
        }

        bool ReadAsciiString(size_t offset, std::wstring* value) const
        {
            if (!value || !Contains(offset, 1))
            {
                return false;
            }

            size_t end = offset;
            while (end < m_count && m_bytes[end] != 0)
            {
                ++end;
            }

            if (end == m_count)
            {
                return false;
            }

            value->assign(m_bytes + offset, m_bytes + end);
            return true;
        }

        bool Contains(size_t offset, size_t length) const
        {
            return offset <= m_count && length <= m_count - offset;
        }

    private:
        const BYTE* m_bytes;
        size_t m_count;
    };

    bool RvaToOffset(
        const ImageReader& reader,
        const PeOptionalFields& optionalHeader,
        const std::vector<IMAGE_SECTION_HEADER>& sections,
        DWORD rva,
        size_t* offset)
    {
        if (!offset)
        {
            return false;
        }

        if (rva < optionalHeader.SizeOfHeaders)
        {
            if (!reader.Contains(rva, 1))
            {
                return false;
            }

            *offset = rva;
            return true;
        }

        for (const auto& section : sections)
        {
            const ULONGLONG sectionSize = (std::max)(
                static_cast<ULONGLONG>(section.Misc.VirtualSize),
                static_cast<ULONGLONG>(section.SizeOfRawData));
            if (rva < section.VirtualAddress ||
                static_cast<ULONGLONG>(rva - section.VirtualAddress) >= sectionSize)
            {
                continue;
            }

            const DWORD delta = rva - section.VirtualAddress;
            if (delta >= section.SizeOfRawData)
            {
                return false;
            }

            const size_t candidate = static_cast<size_t>(section.PointerToRawData) + delta;
            if (!reader.Contains(candidate, 1))
            {
                return false;
            }

            *offset = candidate;
            return true;
        }

        return false;
    }

    void SetError(PeImageInfo* result, const wchar_t* error)
    {
        result->valid = false;
        result->error = error;
    }

    bool IsRvaInDirectory(const IMAGE_DATA_DIRECTORY& directory, DWORD rva)
    {
        return directory.VirtualAddress != 0 &&
            rva >= directory.VirtualAddress &&
            static_cast<ULONGLONG>(rva) < static_cast<ULONGLONG>(directory.VirtualAddress) + directory.Size;
    }

    IMAGE_DATA_DIRECTORY DataDirectory(
        const PeOptionalFields& optionalHeader,
        size_t index)
    {
        if (index >= IMAGE_NUMBEROF_DIRECTORY_ENTRIES ||
            optionalHeader.NumberOfRvaAndSizes <= index)
            return IMAGE_DATA_DIRECTORY{};
        return optionalHeader.DataDirectory[index];
    }

    bool DirectoryFitsImage(
        const PeOptionalFields& optionalHeader,
        const IMAGE_DATA_DIRECTORY& directory)
    {
        if (directory.VirtualAddress == 0 || directory.Size == 0) return true;
        return directory.VirtualAddress < optionalHeader.SizeOfImage &&
            directory.Size <= optionalHeader.SizeOfImage - directory.VirtualAddress;
    }

    struct DelayImportDescriptor final
    {
        DWORD attributes;
        DWORD name;
        DWORD moduleHandle;
        DWORD importAddressTable;
        DWORD importNameTable;
        DWORD boundImportAddressTable;
        DWORD unloadImportAddressTable;
        DWORD timeStamp;
    };

    bool DelayFieldToRva(
        DWORD value,
        bool fieldsAreRvas,
        ULONGLONG imageBase,
        DWORD* rva)
    {
        if (!rva) return false;
        if (value == 0)
        {
            *rva = 0;
            return true;
        }
        if (fieldsAreRvas)
        {
            *rva = value;
            return true;
        }
        if (value < imageBase || static_cast<ULONGLONG>(value) - imageBase > MAXDWORD)
            return false;
        *rva = static_cast<DWORD>(static_cast<ULONGLONG>(value) - imageBase);
        return true;
    }

    bool AppendImportThunks(
        const ImageReader& reader,
        const PeOptionalFields& optionalHeader,
        const std::vector<IMAGE_SECTION_HEADER>& sections,
        const std::wstring& library,
        DWORD lookupTableRva,
        DWORD addressTableRva,
        bool delayLoaded,
        bool thunkValuesAreVas,
        std::vector<ImportedSymbol>* imports,
        PeImageInfo* result)
    {
        if (!imports || lookupTableRva == 0 || addressTableRva == 0 ||
            lookupTableRva >= optionalHeader.SizeOfImage ||
            addressTableRva >= optionalHeader.SizeOfImage)
        {
            SetError(result, delayLoaded
                ? L"A delay-import thunk points outside the image."
                : L"An import thunk points outside the image.");
            return false;
        }

        const bool pe32 = optionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC;
        const size_t width = pe32 ? sizeof(DWORD) : sizeof(ULONGLONG);
        const ULONGLONG ordinalFlag = pe32 ? IMAGE_ORDINAL_FLAG32 : IMAGE_ORDINAL_FLAG64;
        const size_t maximumLookupEntries = (optionalHeader.SizeOfImage - lookupTableRva) / width;
        const size_t maximumAddressEntries = (optionalHeader.SizeOfImage - addressTableRva) / width;
        const size_t maximumEntries = (std::min)(maximumLookupEntries, maximumAddressEntries);
        for (size_t thunkIndex = 0; thunkIndex < maximumEntries; ++thunkIndex)
        {
            DWORD narrow = 0;
            ULONGLONG thunk = 0;
            const ULONGLONG currentLookupRva64 = static_cast<ULONGLONG>(lookupTableRva) +
                thunkIndex * width;
            size_t currentThunkOffset = 0;
            if (currentLookupRva64 > MAXDWORD ||
                !RvaToOffset(reader, optionalHeader, sections,
                    static_cast<DWORD>(currentLookupRva64), &currentThunkOffset) ||
                !(pe32 ? reader.Read(currentThunkOffset, &narrow) : reader.Read(currentThunkOffset, &thunk)))
            {
                SetError(result, delayLoaded
                    ? L"A delay-import thunk table is truncated."
                    : L"An import thunk table is truncated.");
                return false;
            }
            if (pe32) thunk = narrow;
            if (!thunk) return true;

            ImportedSymbol symbol{};
            symbol.library = library;
            symbol.delayLoaded = delayLoaded;
            const ULONGLONG iatRva = static_cast<ULONGLONG>(addressTableRva) +
                thunkIndex * width;
            if (iatRva > MAXDWORD)
            {
                SetError(result, L"An import address table entry exceeds the PE address space.");
                return false;
            }
            symbol.iatRva = static_cast<DWORD>(iatRva);
            symbol.importedByOrdinal = (thunk & ordinalFlag) != 0;
            if (symbol.importedByOrdinal)
            {
                if ((thunk & ~(ordinalFlag | 0xffffull)) != 0)
                {
                    SetError(result, L"An ordinal import thunk contains reserved bits.");
                    return false;
                }
                symbol.ordinal = static_cast<WORD>(thunk & 0xffff);
            }
            else
            {
                ULONGLONG nameValue = thunk;
                if (thunkValuesAreVas)
                {
                    if (nameValue < optionalHeader.ImageBase ||
                        nameValue - optionalHeader.ImageBase > MAXDWORD)
                    {
                        SetError(result, L"A delay-import name has an invalid address.");
                        return false;
                    }
                    nameValue -= optionalHeader.ImageBase;
                }
                size_t nameOffset = 0;
                if (nameValue > MAXDWORD ||
                    !RvaToOffset(reader, optionalHeader, sections,
                        static_cast<DWORD>(nameValue), &nameOffset) ||
                    !reader.Contains(nameOffset, sizeof(WORD)) ||
                    !reader.ReadAsciiString(nameOffset + sizeof(WORD), &symbol.name))
                {
                    SetError(result, delayLoaded
                        ? L"A delay-import function name is malformed."
                        : L"An imported function name is malformed.");
                    return false;
                }
            }
            imports->push_back(std::move(symbol));
        }

        SetError(result, delayLoaded
            ? L"A delay-import thunk table has no terminator."
            : L"An import thunk table has no terminator.");
        return false;
    }
}

bool PeImage::Inspect(const BYTE* bytes, size_t byteCount, PeImageInfo* result)
{
    if (!result)
    {
        return false;
    }

    *result = PeImageInfo{};
    if (!bytes || byteCount == 0)
    {
        SetError(result, L"The guest file is empty.");
        return false;
    }

    const ImageReader reader(bytes, byteCount);
    IMAGE_DOS_HEADER dosHeader{};
    if (!reader.Read(0, &dosHeader) || dosHeader.e_magic != IMAGE_DOS_SIGNATURE || dosHeader.e_lfanew < 0)
    {
        SetError(result, L"The guest is not a valid DOS/PE image.");
        return false;
    }

    const size_t ntOffset = static_cast<size_t>(dosHeader.e_lfanew);
    DWORD signature = 0;
    IMAGE_FILE_HEADER fileHeader{};
    if (!reader.Read(ntOffset, &signature) || signature != IMAGE_NT_SIGNATURE ||
        !reader.Read(ntOffset + sizeof(signature), &fileHeader))
    {
        SetError(result, L"The PE header is truncated or invalid.");
        return false;
    }

    const size_t optionalOffset = ntOffset + sizeof(signature) + sizeof(fileHeader);
    result->machine = fileHeader.Machine;
    PeOptionalFields optionalHeader{};
    if (!ReadPeOptionalFields(bytes, byteCount, optionalOffset, fileHeader, optionalHeader))
    {
        SetError(result, L"Expected a valid i386 PE32 or AMD64 PE32+ optional header.");
        return false;
    }
    if (optionalHeader.SizeOfImage == 0 ||
        optionalHeader.SizeOfHeaders == 0 ||
        optionalHeader.SizeOfHeaders > optionalHeader.SizeOfImage ||
        (optionalHeader.AddressOfEntryPoint >= optionalHeader.SizeOfImage &&
            optionalHeader.AddressOfEntryPoint != 0))
    {
        SetError(result, L"The PE optional header contains invalid image bounds.");
        return false;
    }

    const size_t sectionsOffset = optionalOffset + fileHeader.SizeOfOptionalHeader;
    std::vector<IMAGE_SECTION_HEADER> sections;
    sections.reserve(fileHeader.NumberOfSections);
    for (WORD index = 0; index < fileHeader.NumberOfSections; ++index)
    {
        IMAGE_SECTION_HEADER section{};
        const size_t offset = sectionsOffset + static_cast<size_t>(index) * sizeof(section);
        if (!reader.Read(offset, &section))
        {
            SetError(result, L"The PE section table is truncated.");
            return false;
        }

        sections.push_back(section);
    }

    result->characteristics = fileHeader.Characteristics;
    result->subsystem = optionalHeader.Subsystem;
    result->entryPointRva = optionalHeader.AddressOfEntryPoint;
    result->tlsDirectory = DataDirectory(optionalHeader, IMAGE_DIRECTORY_ENTRY_TLS);

    const IMAGE_DATA_DIRECTORY exportDirectory =
        DataDirectory(optionalHeader, IMAGE_DIRECTORY_ENTRY_EXPORT);
    if (!DirectoryFitsImage(optionalHeader, exportDirectory))
    {
        SetError(result, L"The PE export directory exceeds the virtual image.");
        return false;
    }
    if (exportDirectory.VirtualAddress != 0 && exportDirectory.Size != 0)
    {
        size_t exportOffset = 0;
        IMAGE_EXPORT_DIRECTORY exports{};
        if (!RvaToOffset(reader, optionalHeader, sections, exportDirectory.VirtualAddress, &exportOffset) ||
            !reader.Read(exportOffset, &exports))
        {
            SetError(result, L"The PE export directory points outside the image.");
            return false;
        }
        if (exports.NumberOfFunctions > 65536 || exports.NumberOfNames > exports.NumberOfFunctions)
        {
            SetError(result, L"The PE export directory has invalid entry counts.");
            return false;
        }

        result->exports.resize(exports.NumberOfFunctions);
        for (DWORD index = 0; index < exports.NumberOfFunctions; ++index)
        {
            size_t functionOffset = 0;
            DWORD functionRva = 0;
            const DWORD functionTableRva = exports.AddressOfFunctions + index * sizeof(DWORD);
            if (functionTableRva < exports.AddressOfFunctions ||
                !RvaToOffset(reader, optionalHeader, sections, functionTableRva, &functionOffset) ||
                !reader.Read(functionOffset, &functionRva))
            {
                SetError(result, L"The PE export address table is malformed.");
                return false;
            }

            ExportedSymbol& symbol = result->exports[index];
            symbol.ordinal = exports.Base + index;
            symbol.rva = functionRva;
            if (functionRva != 0 && IsRvaInDirectory(exportDirectory, functionRva))
            {
                size_t forwarderOffset = 0;
                if (!RvaToOffset(reader, optionalHeader, sections, functionRva, &forwarderOffset) ||
                    !reader.ReadAsciiString(forwarderOffset, &symbol.forwarder))
                {
                    SetError(result, L"A PE export forwarder is malformed.");
                    return false;
                }
            }
        }

        for (DWORD index = 0; index < exports.NumberOfNames; ++index)
        {
            size_t nameRvaOffset = 0;
            size_t ordinalOffset = 0;
            DWORD nameRva = 0;
            WORD ordinalIndex = 0;
            const DWORD nameTableRva = exports.AddressOfNames + index * sizeof(DWORD);
            const DWORD ordinalTableRva = exports.AddressOfNameOrdinals + index * sizeof(WORD);
            if (nameTableRva < exports.AddressOfNames || ordinalTableRva < exports.AddressOfNameOrdinals ||
                !RvaToOffset(reader, optionalHeader, sections, nameTableRva, &nameRvaOffset) ||
                !reader.Read(nameRvaOffset, &nameRva) ||
                !RvaToOffset(reader, optionalHeader, sections, ordinalTableRva, &ordinalOffset) ||
                !reader.Read(ordinalOffset, &ordinalIndex) || ordinalIndex >= result->exports.size())
            {
                SetError(result, L"The PE export name table is malformed.");
                return false;
            }

            size_t nameOffset = 0;
            if (!RvaToOffset(reader, optionalHeader, sections, nameRva, &nameOffset) ||
                !reader.ReadAsciiString(nameOffset, &result->exports[ordinalIndex].name))
            {
                SetError(result, L"A PE export name is malformed.");
                return false;
            }
        }
    }

    const IMAGE_DATA_DIRECTORY importDirectory =
        DataDirectory(optionalHeader, IMAGE_DIRECTORY_ENTRY_IMPORT);
    if (!DirectoryFitsImage(optionalHeader, importDirectory))
    {
        SetError(result, L"The PE import directory exceeds the virtual image.");
        return false;
    }
    if (importDirectory.VirtualAddress != 0 && importDirectory.Size != 0)
    {
        size_t importOffset = 0;
        if (!RvaToOffset(reader, optionalHeader, sections, importDirectory.VirtualAddress, &importOffset))
        {
            SetError(result, L"The PE import directory points outside the image.");
            return false;
        }

        bool terminated = false;
        const size_t maximumDescriptors = importDirectory.Size / sizeof(IMAGE_IMPORT_DESCRIPTOR);
        if (maximumDescriptors == 0)
        {
            SetError(result, L"The PE import directory is too small for a descriptor.");
            return false;
        }
        for (size_t descriptorIndex = 0; descriptorIndex < maximumDescriptors; ++descriptorIndex)
        {
            IMAGE_IMPORT_DESCRIPTOR descriptor{};
            const ULONGLONG descriptorRva64 =
                static_cast<ULONGLONG>(importDirectory.VirtualAddress) +
                descriptorIndex * sizeof(descriptor);
            size_t descriptorOffset = 0;
            if (descriptorRva64 > MAXDWORD ||
                !RvaToOffset(reader, optionalHeader, sections,
                    static_cast<DWORD>(descriptorRva64), &descriptorOffset) ||
                !reader.Read(descriptorOffset, &descriptor))
            {
                SetError(result, L"The PE import descriptor table is truncated.");
                return false;
            }
            if (descriptor.Name == 0 && descriptor.OriginalFirstThunk == 0 && descriptor.FirstThunk == 0)
            {
                terminated = true;
                break;
            }

            size_t libraryOffset = 0;
            std::wstring library;
            if (!RvaToOffset(reader, optionalHeader, sections, descriptor.Name, &libraryOffset) ||
                !reader.ReadAsciiString(libraryOffset, &library))
            {
                SetError(result, L"An imported DLL name is malformed.");
                return false;
            }
            const DWORD lookup = descriptor.OriginalFirstThunk
                ? descriptor.OriginalFirstThunk : descriptor.FirstThunk;
            if (!AppendImportThunks(reader, optionalHeader, sections, library,
                lookup, descriptor.FirstThunk, false, false, &result->imports, result))
                return false;
        }
        if (!terminated)
        {
            SetError(result, L"The import descriptor table has no terminator.");
            return false;
        }
    }

    const IMAGE_DATA_DIRECTORY delayDirectory =
        DataDirectory(optionalHeader, IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT);
    if (!DirectoryFitsImage(optionalHeader, delayDirectory))
    {
        SetError(result, L"The PE delay-import directory exceeds the virtual image.");
        return false;
    }
    if (delayDirectory.VirtualAddress != 0 && delayDirectory.Size != 0)
    {
        size_t delayOffset = 0;
        if (!RvaToOffset(reader, optionalHeader, sections,
            delayDirectory.VirtualAddress, &delayOffset))
        {
            SetError(result, L"The PE delay-import directory points outside the image.");
            return false;
        }

        bool terminated = false;
        const size_t maximumDescriptors = delayDirectory.Size / sizeof(DelayImportDescriptor);
        if (maximumDescriptors == 0)
        {
            SetError(result, L"The PE delay-import directory is too small for a descriptor.");
            return false;
        }
        for (size_t descriptorIndex = 0; descriptorIndex < maximumDescriptors; ++descriptorIndex)
        {
            DelayImportDescriptor descriptor{};
            const ULONGLONG descriptorRva64 =
                static_cast<ULONGLONG>(delayDirectory.VirtualAddress) +
                descriptorIndex * sizeof(descriptor);
            size_t descriptorOffset = 0;
            if (descriptorRva64 > MAXDWORD ||
                !RvaToOffset(reader, optionalHeader, sections,
                    static_cast<DWORD>(descriptorRva64), &descriptorOffset) ||
                !reader.Read(descriptorOffset, &descriptor))
            {
                SetError(result, L"The PE delay-import descriptor table is truncated.");
                return false;
            }
            if (descriptor.attributes == 0 && descriptor.name == 0 &&
                descriptor.importAddressTable == 0 && descriptor.importNameTable == 0)
            {
                terminated = true;
                break;
            }
            if ((descriptor.attributes & ~1u) != 0)
            {
                SetError(result, L"The PE delay-import descriptor uses unsupported attributes.");
                return false;
            }

            const bool fieldsAreRvas = (descriptor.attributes & 1u) != 0;
            DWORD nameRva = 0;
            DWORD iatRva = 0;
            DWORD intRva = 0;
            if (!DelayFieldToRva(descriptor.name, fieldsAreRvas,
                    optionalHeader.ImageBase, &nameRva) ||
                !DelayFieldToRva(descriptor.importAddressTable, fieldsAreRvas,
                    optionalHeader.ImageBase, &iatRva) ||
                !DelayFieldToRva(descriptor.importNameTable, fieldsAreRvas,
                    optionalHeader.ImageBase, &intRva))
            {
                SetError(result, L"The PE delay-import descriptor contains an invalid VA.");
                return false;
            }
            if (intRva == 0) intRva = iatRva;

            size_t libraryOffset = 0;
            std::wstring library;
            if (!RvaToOffset(reader, optionalHeader, sections, nameRva, &libraryOffset) ||
                !reader.ReadAsciiString(libraryOffset, &library))
            {
                SetError(result, L"A delay-imported DLL name is malformed.");
                return false;
            }
            if (!AppendImportThunks(reader, optionalHeader, sections, library,
                intRva, iatRva, true, !fieldsAreRvas, &result->imports, result))
                return false;
        }
        if (!terminated)
        {
            SetError(result, L"The delay-import descriptor table has no terminator.");
            return false;
        }
    }

    result->valid = true;
    return true;
}
