#pragma once
#include "Bridge/ImportBinder.h"

namespace Win32Bridge { namespace Bridge {
    class GuestModuleLoader;
    bool HasHostXAudio(unsigned version);
    ImportResolution ResolveAudioImport(const ImportedSymbol& symbol);
    void StopGuestAudio(GuestModuleLoader* owner);
    void ReleaseGuestAudio(GuestModuleLoader* owner);
} }
