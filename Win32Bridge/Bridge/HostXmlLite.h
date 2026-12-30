#pragma once

#include "Bridge/CompatibilityCatalog.h"
#include <xmllite.h>

namespace Win32Bridge { namespace Bridge {
    // XmlLite consumes COM streams. Guest file access stays with the stream implementation.
    inline ImportResolution ResolveHostXmlLite(const ImportedSymbol& symbol)
    {
        if (symbol.importedByOrdinal || _wcsicmp(symbol.library.c_str(), L"xmllite.dll") != 0)
            return { ImportDisposition::Unsupported, L"", 0 };

        struct Factory
        {
            LPCWSTR name;
            ULONGLONG address;
        };
        static const Factory factories[] = {
            {L"CreateXmlReader", reinterpret_cast<ULONGLONG>(&::CreateXmlReader)},
            {L"CreateXmlReaderInputWithEncodingCodePage", reinterpret_cast<ULONGLONG>(&::CreateXmlReaderInputWithEncodingCodePage)},
            {L"CreateXmlReaderInputWithEncodingName", reinterpret_cast<ULONGLONG>(&::CreateXmlReaderInputWithEncodingName)},
            {L"CreateXmlWriter", reinterpret_cast<ULONGLONG>(&::CreateXmlWriter)},
            {L"CreateXmlWriterOutputWithEncodingCodePage", reinterpret_cast<ULONGLONG>(&::CreateXmlWriterOutputWithEncodingCodePage)},
            {L"CreateXmlWriterOutputWithEncodingName", reinterpret_cast<ULONGLONG>(&::CreateXmlWriterOutputWithEncodingName)}
        };
        for (const auto& factory : factories)
            if (symbol.name == factory.name)
                return { ImportDisposition::NeedsBridge, L"Host XmlLite (Windows SDK WindowsApp.lib).", factory.address };
        return { ImportDisposition::Unsupported, L"", 0 };
    }
}}
