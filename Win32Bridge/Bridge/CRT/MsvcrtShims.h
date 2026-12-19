#pragma once

#include "Bridge/CompatibilityCatalog.h"

namespace Win32Bridge
{
namespace Bridge
{
    ImportResolution ResolveMsvcrtImport(const ImportedSymbol& symbol);
    // Borrowed from the current guest CRT until its next argv configuration.
    int GetCrtStartupView(int mode, wchar_t**& arguments, wchar_t**& environment, const wchar_t*& program);
}
}
