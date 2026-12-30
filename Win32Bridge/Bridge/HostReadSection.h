#pragma once
#include <windows.h>
#include <fileapifromapp.h>
// SDK 26100 emits shell RPC prototypes in the app partition but guards
// their parameter declarations behind the desktop partition.
#if !WINAPI_FAMILY_PARTITION(WINAPI_PARTITION_DESKTOP)
typedef struct _CMINVOKECOMMANDINFO CMINVOKECOMMANDINFO;
struct CMINVOKECOMMANDINFOEX_REMOTE;
typedef DWORD SHGDNF;
#endif
#include <WindowsStorageCOM.h>
#include <wrl/client.h>
#include <cstring>

namespace Win32Bridge { namespace Bridge {
    inline HANDLE OpenHostReadHandle(IUnknown* item, bool attributesOnly = false)
    {
        Microsoft::WRL::ComPtr<IStorageItemHandleAccess> access;
        if (!item || FAILED(item->QueryInterface(IID_PPV_ARGS(&access)))) return INVALID_HANDLE_VALUE;
        HANDLE file = nullptr;
        const auto share = HSO_SHARE_READ | HSO_SHARE_DELETE;
        const HRESULT hr = access->Create(attributesOnly ? HAO_READ_ATTRIBUTES : HAO_READ,
            attributesOnly ? share | HSO_SHARE_WRITE : share, HO_NONE, nullptr, &file);
        return SUCCEEDED(hr) && file ? file : INVALID_HANDLE_VALUE;
    }

    inline bool EligibleHostWriter(bool upperLayer, bool directory, DWORD access, DWORD flags)
    {
        // Append-only, attribute-only, lower-layer and special I/O modes must
        // keep the stream path. Never broaden rights when reopening a writer.
        return upperLayer && !directory && (access & (GENERIC_WRITE | GENERIC_ALL)) &&
            !(flags & (FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_NO_BUFFERING |
                FILE_FLAG_OVERLAPPED));
    }

    inline HANDLE OpenHostWriter(IUnknown* item, bool readable)
    {
        Microsoft::WRL::ComPtr<IStorageItemHandleAccess> access;
        if (!item || FAILED(item->QueryInterface(IID_PPV_ARGS(&access)))) return INVALID_HANDLE_VALUE;
        HANDLE file = nullptr;
        const auto rights = readable ? HAO_READ | HAO_WRITE : HAO_WRITE;
        const HRESULT hr = access->Create(rights, HSO_SHARE_READ | HSO_SHARE_WRITE | HSO_SHARE_DELETE,
            HO_NONE, nullptr, &file);
        return SUCCEEDED(hr) && file ? file : INVALID_HANDLE_VALUE;
    }

    inline bool CanRetryHostTransfer(DWORD error, DWORD transferred)
    {
        return !transferred && (error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_FUNCTION ||
            error == ERROR_CALL_NOT_IMPLEMENTED);
    }

    // The caller holds the guest file-description and range locks. The
    // private synchronous handle's cursor is never the guest's logical cursor.
    inline DWORD WriteHostAt(HANDLE file, ULONGLONG offset, const void* buffer, DWORD count, DWORD& written)
    {
        written = 0;
        LARGE_INTEGER at{};
        at.QuadPart = static_cast<LONGLONG>(offset);
        if (at.QuadPart < 0) return ERROR_INVALID_PARAMETER;
        if (!::SetFilePointerEx(file, at, nullptr, FILE_BEGIN) ||
            !::WriteFile(file, buffer, count, &written, nullptr)) return ::GetLastError();
        return written == count ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
    }

    inline HANDLE MapHostFileHandle(HANDLE file, ULONGLONG size, DWORD protection, bool writable)
    {
        if (protection != PAGE_READONLY && protection != PAGE_WRITECOPY &&
            !(writable && protection == PAGE_READWRITE)) return nullptr;
        FILE_STANDARD_INFO info{};
        if (!size || !::GetFileInformationByHandleEx(file, FileStandardInfo, &info, sizeof(info)) ||
            info.Directory || info.DeletePending || info.EndOfFile.QuadPart <= 0 ||
            size > static_cast<ULONGLONG>(info.EndOfFile.QuadPart)) return nullptr;
        return ::CreateFileMappingFromApp(file, nullptr, protection, size, nullptr);
    }

    inline HANDLE MapHostReadHandle(HANDLE file, ULONGLONG size, DWORD protection)
    {
        return MapHostFileHandle(file, size, protection, false);
    }

    // A path can change between opening the WinRT stream and creating the section.
    // Only accept the reopened file if the retained handle identifies the same object.
    inline HANDLE OpenVerifiedHostReader(HANDLE original, LPCWSTR path)
    {
        if (original == INVALID_HANDLE_VALUE || !path || !*path) return INVALID_HANDLE_VALUE;
        FILE_ID_INFO expected{}, actual{};
        if (!::GetFileInformationByHandleEx(original, FileIdInfo, &expected, sizeof(expected)))
            return INVALID_HANDLE_VALUE;
        const HANDLE file = ::CreateFile2FromAppW(path, GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_DELETE, OPEN_EXISTING, nullptr);
        if (file == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
        if (::GetFileInformationByHandleEx(file, FileIdInfo, &actual, sizeof(actual)) &&
            actual.VolumeSerialNumber == expected.VolumeSerialNumber &&
            std::memcmp(&actual.FileId, &expected.FileId, sizeof(actual.FileId)) == 0)
            return file;
        ::CloseHandle(file);
        return INVALID_HANDLE_VALUE;
    }
}}
