#pragma once
#include "Bridge/CompatibilityCatalog.h"
#include <objidl.h>
#include <memory>
namespace Win32Bridge { namespace Bridge {
class GuestStorageContext;
HRESULT OpenGuestFileStream(LPCWSTR path, DWORD access, IStream** stream, const std::shared_ptr<GuestStorageContext>& storage = {});
HRESULT BorrowGuestFileStream(HANDLE file, IStream** stream, const std::shared_ptr<GuestStorageContext>& storage = {});
HRESULT OpenGuestFileLockBytes(LPCWSTR path, DWORD mode, DWORD share, DWORD disposition, ILockBytes** bytes);
ImportResolution ResolveFileStreamImport(const ImportedSymbol& symbol);
} }
