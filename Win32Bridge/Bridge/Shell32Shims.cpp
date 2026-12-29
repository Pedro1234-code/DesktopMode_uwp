#include "pch.h"
#include "Bridge/Comdlg32Shims.h"
#include "Bridge/Shell32Shims.h"
#include "Bridge/Kernel32Shims.h"
#include "Bridge/CommonControlsShims.h"
#include "Bridge/DialogResources.h"
#include "Bridge/GuestResources.h"
#include "Bridge/GuestStorage.h"
#include "Bridge/OleShims.h"
#include "Bridge/PeMapper.h"
#include "Bridge/RuntimeDiagnostics.h"
#include "Bridge/User32Shims.h"
#include "Bridge/Win32Shims.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstddef>
#include <new>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace
{
    // Guest ABI layout of SHFILEOPSTRUCTW. It deliberately avoids the
    // desktop-only shell header while retaining the x64 field ordering.
    struct GuestShellFileOperationW final
    {
        HWND owner;
        UINT operation;
        LPCWSTR from;
        LPCWSTR to;
        WORD flags;
        BOOL anyOperationsAborted;
        PVOID nameMappings;
        LPCWSTR progressTitle;
    };
    static_assert(sizeof(GuestShellFileOperationW) == 56, "SHFILEOPSTRUCTW x64 guest ABI mismatch");

    struct GuestShellFileInfoW final
    {
        HICON icon;
        int iconIndex;
        DWORD attributes;
        wchar_t displayName[MAX_PATH];
        wchar_t typeName[80];
    };
    static_assert(sizeof(GuestShellFileInfoW) == 696, "SHFILEINFOW x64 guest ABI mismatch");

    struct GuestShellExecuteInfoW final
    {
        DWORD structureSize;
        ULONG mask;
        HWND owner;
        LPCWSTR verb;
        LPCWSTR file;
        LPCWSTR parameters;
        LPCWSTR directory;
        INT showCommand;
        HINSTANCE resultInstance;
        PVOID idList;
        LPCWSTR className;
        HKEY classKey;
        DWORD hotKey;
        HANDLE iconOrMonitor;
        HANDLE process;
    };
    static_assert(sizeof(GuestShellExecuteInfoW) == 112,
        "SHELLEXECUTEINFOW x64 guest ABI mismatch");

    constexpr ULONG SeeMaskNoCloseProcess = 0x00000040;
    constexpr INT_PTR ShellErrorFileNotFound = 2;
    constexpr INT_PTR ShellErrorAccessDenied = 5;
    constexpr INT_PTR ShellErrorNoAssociation = 31;

    bool IsExecutableShellTarget(const std::wstring& path)
    {
        const size_t dot = path.find_last_of(L'.');
        if (dot == std::wstring::npos) return false;
        const wchar_t* extension = path.c_str() + dot;
        return _wcsicmp(extension, L".exe") == 0 ||
            _wcsicmp(extension, L".com") == 0;
    }

    constexpr UINT ShellFileMove = 0x0001;
    constexpr UINT ShellFileCopy = 0x0002;
    constexpr UINT ShellFileDelete = 0x0003;
    constexpr UINT ShellFileRename = 0x0004;
    constexpr WORD VirtualPidlMagic = 0x4257; // "WB", bridge-owned PIDL.
    constexpr int CsidlDesktop = 0x0000;
    constexpr int CsidlDrives = 0x0011;
    constexpr UINT ShgfiIcon = 0x00000100;
    constexpr UINT ShgfiSysIconIndex = 0x00004000;
    constexpr UINT ShgfiSmallIcon = 0x00000001;

    struct ShellImageList final
    {
        Win32Bridge::Bridge::GuestImageList handle = nullptr;
        HICON file = nullptr;
        HICON folder = nullptr;
    };
    std::mutex g_shellImagesLock;
    ShellImageList g_smallShellImages;
    ShellImageList g_largeShellImages;

    ShellImageList* EnsureShellImages(bool useSmallIcons)
    {
        std::lock_guard<std::mutex> guard(g_shellImagesLock);
        ShellImageList& images = useSmallIcons ? g_smallShellImages : g_largeShellImages;
        if (images.handle) return &images;
        const int extent = useSmallIcons ? 16 : 32;
        images.handle = Win32Bridge::Bridge::BridgeImageListCreate(extent, extent, 0, 2, 1);
        images.file = Win32Bridge::Bridge::CreateGuestShellIcon(false, extent);
        images.folder = Win32Bridge::Bridge::CreateGuestShellIcon(true, extent);
        if (!images.handle || !images.file || !images.folder ||
            Win32Bridge::Bridge::BridgeImageListReplaceIcon(images.handle, -1, images.file) != 0 ||
            Win32Bridge::Bridge::BridgeImageListReplaceIcon(images.handle, -1, images.folder) != 1)
        {
            if (images.handle) Win32Bridge::Bridge::BridgeImageListDestroy(images.handle);
            images = ShellImageList{};
            return nullptr;
        }
        return &images;
    }

    // PIDLs normally identify shell-namespace objects. The UWP bridge has no
    // host desktop namespace to expose, so its PIDLs describe nodes in one
    // private, LocalFolder-backed hierarchy instead:
    // Desktop -> Computer -> C: -> drive_c contents.
    //
    // Keeping the node type in the PIDL is essential. A path alone cannot
    // distinguish Desktop, Computer and C:\\, and was the reason the old
    // adapter returned a repeated "Computer" item for every enumeration.
    enum class VirtualShellNode : USHORT
    {
        Desktop = 1,
        Computer = 2,
        Drive = 3,
        Directory = 4,
        File = 5,
    };

    struct VirtualPidl final
    {
        USHORT size;
        USHORT magic;
        VirtualShellNode node;
        USHORT reserved;
        wchar_t path[MAX_PATH];
        USHORT terminator;
    };

    struct VirtualPidlData final
    {
        VirtualShellNode node;
        wchar_t path[MAX_PATH];
    };

    PVOID CreateVirtualPidl(VirtualShellNode node, const wchar_t* path)
    {
        auto* pidl = static_cast<VirtualPidl*>(Win32Bridge::Bridge::BridgeCoTaskMemAlloc(sizeof(VirtualPidl)));
        if (!pidl)
        {
            return nullptr;
        }
        ZeroMemory(pidl, sizeof(*pidl));
        pidl->size = static_cast<USHORT>(offsetof(VirtualPidl, terminator));
        pidl->magic = VirtualPidlMagic;
        pidl->node = node;
        wcsncpy_s(pidl->path, _countof(pidl->path), path ? path : L"", _TRUNCATE);
        return pidl;
    }

    bool ReadVirtualPidl(PVOID value, VirtualPidlData* data)
    {
        if (!value || !data)
        {
            return false;
        }
        __try
        {
            const auto* pidl = static_cast<const VirtualPidl*>(value);
            if (pidl->size != offsetof(VirtualPidl, terminator) ||
                pidl->magic != VirtualPidlMagic ||
                pidl->terminator != 0)
            {
                return false;
            }
            size_t length = 0;
            while (length < MAX_PATH && pidl->path[length] != L'\0')
            {
                ++length;
            }
            if (length == MAX_PATH)
            {
                return false;
            }
            if (pidl->node < VirtualShellNode::Desktop || pidl->node > VirtualShellNode::File)
            {
                return false;
            }
            data->node = pidl->node;
            memcpy(data->path, pidl->path, sizeof(data->path));
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    // ABI-only IShellFolder/IEnumIDList/IContextMenu implementation. This is the
    // Wine-style shell boundary translated to the bridge's LocalFolder-backed
    // namespace: it exposes one virtual drive, not the host desktop.
    struct VirtualEnumIdList;
    struct VirtualShellFolder;
    struct VirtualContextMenu;
    using QueryInterfaceProc = HRESULT(STDMETHODCALLTYPE*)(void*, REFIID, void**);
    using AddRefProc = ULONG(STDMETHODCALLTYPE*)(void*);
    using ReleaseProc = ULONG(STDMETHODCALLTYPE*)(void*);

    struct EnumIdListVTable final
    {
        QueryInterfaceProc queryInterface;
        AddRefProc addRef;
        ReleaseProc release;
        HRESULT(STDMETHODCALLTYPE* next)(void*, ULONG, PVOID*, ULONG*);
        HRESULT(STDMETHODCALLTYPE* skip)(void*, ULONG);
        HRESULT(STDMETHODCALLTYPE* reset)(void*);
        HRESULT(STDMETHODCALLTYPE* clone)(void*, void**);
    };

    struct ShellFolderVTable final
    {
        QueryInterfaceProc queryInterface;
        AddRefProc addRef;
        ReleaseProc release;
        HRESULT(STDMETHODCALLTYPE* parseDisplayName)(void*, HWND, PVOID, LPWSTR, ULONG*, PVOID*, ULONG*);
        HRESULT(STDMETHODCALLTYPE* enumObjects)(void*, HWND, DWORD, void**);
        HRESULT(STDMETHODCALLTYPE* bindToObject)(void*, PVOID, PVOID, REFIID, void**);
        HRESULT(STDMETHODCALLTYPE* bindToStorage)(void*, PVOID, PVOID, REFIID, void**);
        HRESULT(STDMETHODCALLTYPE* compareIds)(void*, LPARAM, PVOID, PVOID);
        HRESULT(STDMETHODCALLTYPE* createViewObject)(void*, HWND, REFIID, void**);
        HRESULT(STDMETHODCALLTYPE* getAttributesOf)(void*, UINT, PVOID const*, DWORD*);
        HRESULT(STDMETHODCALLTYPE* getUiObjectOf)(void*, HWND, UINT, PVOID const*, REFIID, UINT*, void**);
        HRESULT(STDMETHODCALLTYPE* getDisplayNameOf)(void*, PVOID, DWORD, PVOID);
        HRESULT(STDMETHODCALLTYPE* setNameOf)(void*, HWND, PVOID, LPCWSTR, DWORD, PVOID*);
    };

    struct ContextMenuVTable final
    {
        QueryInterfaceProc queryInterface;
        AddRefProc addRef;
        ReleaseProc release;
        HRESULT(STDMETHODCALLTYPE* queryContextMenu)(void*, HMENU, UINT, UINT, UINT, UINT);
        HRESULT(STDMETHODCALLTYPE* invokeCommand)(void*, const void*);
        HRESULT(STDMETHODCALLTYPE* getCommandString)(void*, UINT_PTR, UINT, UINT*, LPSTR, UINT);
    };

    // CMINVOKECOMMANDINFO/CMINVOKECOMMANDINFOEX guest ABI layouts.  Keeping
    // these declarations local avoids a dependency on desktop shell headers.
    struct GuestInvokeCommandInfo final
    {
        DWORD size;
        DWORD mask;
        HWND owner;
        LPCSTR verb;
        LPCSTR parameters;
        LPCSTR directory;
        int show;
        DWORD hotKey;
        HANDLE icon;
    };
    static_assert(sizeof(GuestInvokeCommandInfo) == 56,
        "CMINVOKECOMMANDINFO x64 guest ABI mismatch");

    struct GuestInvokeCommandInfoEx final
    {
        DWORD size;
        DWORD mask;
        HWND owner;
        LPCSTR verb;
        LPCSTR parameters;
        LPCSTR directory;
        int show;
        DWORD hotKey;
        HANDLE icon;
        LPCSTR title;
        LPCWSTR verbWide;
        LPCWSTR parametersWide;
        LPCWSTR directoryWide;
        LPCWSTR titleWide;
        POINT invokePoint;
    };
    static_assert(sizeof(GuestInvokeCommandInfoEx) == 104,
        "CMINVOKECOMMANDINFOEX x64 guest ABI mismatch");

    struct GuestMenuItemInfoW final
    {
        UINT size;
        UINT mask;
        UINT type;
        UINT state;
        UINT identifier;
        HMENU subMenu;
        HBITMAP checkedBitmap;
        HBITMAP uncheckedBitmap;
        ULONG_PTR itemData;
        LPWSTR text;
        UINT textLength;
        HBITMAP itemBitmap;
    };

    std::wstring FileNameFromGuestPath(const std::wstring& path);
    std::wstring JoinGuestPath(const std::wstring& folder, const std::wstring& name);

    std::wstring ShellDisplayName(VirtualShellNode node, const std::wstring& path)
    {
        switch (node)
        {
        case VirtualShellNode::Desktop: return L"Desktop";
        case VirtualShellNode::Computer: return L"Computer";
        case VirtualShellNode::Drive: return L"Local Disk (C:)";
        default:
            {
                std::wstring value = FileNameFromGuestPath(path);
                return value.empty() ? path : value;
            }
        }
    }

    VirtualShellNode NodeForGuestPath(const std::wstring& path)
    {
        if (_wcsicmp(path.c_str(), L"C:\\") == 0 || _wcsicmp(path.c_str(), L"C:") == 0)
        {
            return VirtualShellNode::Drive;
        }
        const DWORD attributes = Win32Bridge::Bridge::BridgeGetFileAttributesW(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)
            ? VirtualShellNode::Directory
            : VirtualShellNode::File;
    }

    struct VirtualEnumIdList final
    {
        const EnumIdListVTable* vtable;
        std::atomic<ULONG> references{ 1 };
        std::vector<VirtualPidlData> items;
        size_t cursor = 0;
    };

    struct VirtualShellFolder final
    {
        const ShellFolderVTable* vtable;
        std::atomic<ULONG> references{ 1 };
        VirtualShellNode node = VirtualShellNode::Desktop;
        std::wstring path;
    };

    struct VirtualContextMenu final
    {
        const ContextMenuVTable* vtable;
        std::atomic<ULONG> references{ 1 };
        HWND owner = nullptr;
        std::vector<VirtualPidlData> items;
    };

    VirtualEnumIdList* CreateVirtualEnumIdList(std::vector<VirtualPidlData> items = {});
    VirtualShellFolder* CreateVirtualShellFolder(VirtualShellNode node = VirtualShellNode::Desktop,
        const std::wstring& path = std::wstring());
    VirtualContextMenu* CreateVirtualContextMenu(
        HWND owner, std::vector<VirtualPidlData> items);

    constexpr GUID VirtualIidEnumIdList =
        { 0x000214f2, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };
    constexpr GUID VirtualIidShellFolder =
        { 0x000214e6, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };
    constexpr GUID VirtualIidContextMenu =
        { 0x000214e4, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };

    HRESULT STDMETHODCALLTYPE EnumQueryInterface(void* self, REFIID iid, void** object)
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (!IsEqualGUID(iid, IID_IUnknown) && !IsEqualGUID(iid, VirtualIidEnumIdList)) return E_NOINTERFACE;
        auto* value = static_cast<VirtualEnumIdList*>(self);
        ++value->references;
        *object = value;
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE EnumAddRef(void* self)
    {
        return ++static_cast<VirtualEnumIdList*>(self)->references;
    }

    ULONG STDMETHODCALLTYPE EnumRelease(void* self)
    {
        auto* value = static_cast<VirtualEnumIdList*>(self);
        const ULONG remaining = --value->references;
        if (!remaining) delete value;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE EnumNext(void* self, ULONG count, PVOID* items, ULONG* fetched)
    {
        if (!items || count == 0) return E_INVALIDARG;
        if (fetched) *fetched = 0;
        auto* value = static_cast<VirtualEnumIdList*>(self);
        ULONG returned = 0;
        while (returned < count && value->cursor < value->items.size())
        {
            const VirtualPidlData& source = value->items[value->cursor++];
            items[returned] = CreateVirtualPidl(source.node, source.path);
            if (!items[returned])
            {
                while (returned > 0) Win32Bridge::Bridge::BridgeCoTaskMemFree(items[--returned]);
                return E_OUTOFMEMORY;
            }
            ++returned;
        }
        if (fetched) *fetched = returned;
        return returned == count ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE EnumSkip(void* self, ULONG count)
    {
        auto* value = static_cast<VirtualEnumIdList*>(self);
        const size_t remaining = value->items.size() - (std::min)(value->cursor, value->items.size());
        const size_t skipped = (std::min)(remaining, static_cast<size_t>(count));
        value->cursor += skipped;
        return skipped == count ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE EnumReset(void* self)
    {
        static_cast<VirtualEnumIdList*>(self)->cursor = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE EnumClone(void* self, void** clone)
    {
        if (!clone) return E_POINTER;
        *clone = nullptr;
        auto* source = static_cast<VirtualEnumIdList*>(self);
        auto* value = CreateVirtualEnumIdList(source->items);
        if (!value) return E_OUTOFMEMORY;
        value->cursor = source->cursor;
        *clone = value;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE FolderQueryInterface(void* self, REFIID iid, void** object)
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (!IsEqualGUID(iid, IID_IUnknown) && !IsEqualGUID(iid, VirtualIidShellFolder)) return E_NOINTERFACE;
        auto* value = static_cast<VirtualShellFolder*>(self);
        ++value->references;
        *object = value;
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE FolderAddRef(void* self)
    {
        return ++static_cast<VirtualShellFolder*>(self)->references;
    }

    ULONG STDMETHODCALLTYPE FolderRelease(void* self)
    {
        auto* value = static_cast<VirtualShellFolder*>(self);
        const ULONG remaining = --value->references;
        if (!remaining) delete value;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE FolderParseDisplayName(void* self, HWND, PVOID, LPWSTR name, ULONG*, PVOID* item, ULONG*)
    {
        if (!item) return E_POINTER;
        const auto* folder = static_cast<VirtualShellFolder*>(self);
        const std::wstring requested = name ? name : L"";
        VirtualShellNode node = VirtualShellNode::File;
        std::wstring path;
        if (folder->node == VirtualShellNode::Desktop && _wcsicmp(requested.c_str(), L"Computer") == 0)
        {
            node = VirtualShellNode::Computer;
        }
        else if (folder->node == VirtualShellNode::Computer &&
            (_wcsicmp(requested.c_str(), L"C:") == 0 || _wcsicmp(requested.c_str(), L"C:\\") == 0))
        {
            node = VirtualShellNode::Drive;
            path = L"C:\\";
        }
        else
        {
            path = requested.size() >= 2 && requested[1] == L':'
                ? requested
                : JoinGuestPath(folder->path, requested);
            node = NodeForGuestPath(path);
        }
        *item = CreateVirtualPidl(node, path.c_str());
        return *item ? S_OK : E_OUTOFMEMORY;
    }

    std::vector<VirtualPidlData> EnumerateFolderChildren(const VirtualShellFolder& folder)
    {
        std::vector<VirtualPidlData> items;
        if (folder.node == VirtualShellNode::Desktop)
        {
            VirtualPidlData computer = {};
            computer.node = VirtualShellNode::Computer;
            items.push_back(computer);
            return items;
        }
        if (folder.node == VirtualShellNode::Computer)
        {
            VirtualPidlData drive = {};
            drive.node = VirtualShellNode::Drive;
            wcscpy_s(drive.path, L"C:\\");
            items.push_back(drive);
            return items;
        }
        if (folder.node != VirtualShellNode::Drive && folder.node != VirtualShellNode::Directory)
        {
            return items;
        }

        const std::wstring pattern = JoinGuestPath(folder.path, L"*");
        WIN32_FIND_DATAW entry = {};
        HANDLE search = Win32Bridge::Bridge::BridgeFindFirstFileW(pattern.c_str(), &entry);
        if (search == INVALID_HANDLE_VALUE)
        {
            Win32Bridge::Bridge::RuntimeDiagnostics::Record(L"SHELL: namespace folder enumeration found no guest items.");
            return items;
        }
        do
        {
            if (wcscmp(entry.cFileName, L".") == 0 || wcscmp(entry.cFileName, L"..") == 0)
            {
                continue;
            }
            VirtualPidlData child = {};
            const std::wstring childPath = JoinGuestPath(folder.path, entry.cFileName);
            child.node = (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                ? VirtualShellNode::Directory
                : VirtualShellNode::File;
            wcsncpy_s(child.path, childPath.c_str(), _TRUNCATE);
            items.push_back(child);
        } while (Win32Bridge::Bridge::BridgeFindNextFileW(search, &entry));
        Win32Bridge::Bridge::BridgeFindClose(search);
        Win32Bridge::Bridge::RuntimeDiagnostics::Record(
            L"SHELL: namespace enumerated LocalStorage drive_c folder.");
        return items;
    }

    HRESULT STDMETHODCALLTYPE FolderEnumObjects(void* self, HWND, DWORD, void** enumeration)
    {
        if (!enumeration) return E_POINTER;
        *enumeration = nullptr;
        auto* folder = static_cast<VirtualShellFolder*>(self);
        auto* value = CreateVirtualEnumIdList(EnumerateFolderChildren(*folder));
        if (!value) return E_OUTOFMEMORY;
        *enumeration = value;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE FolderBindToObject(void*, PVOID item, PVOID, REFIID iid, void** object)
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (!IsEqualGUID(iid, IID_IUnknown) && !IsEqualGUID(iid, VirtualIidShellFolder)) return E_NOINTERFACE;
        VirtualPidlData child = {};
        if (!ReadVirtualPidl(item, &child)) return E_INVALIDARG;
        auto* value = CreateVirtualShellFolder(child.node, child.path);
        if (!value) return E_OUTOFMEMORY;
        *object = value;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE FolderBindToStorage(void*, PVOID, PVOID, REFIID, void**) { return E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE FolderCompareIds(void*, LPARAM columnAndFlags,
        PVOID leftValue, PVOID rightValue)
    {
        VirtualPidlData left{};
        VirtualPidlData right{};
        if (!ReadVirtualPidl(leftValue, &left) ||
            !ReadVirtualPidl(rightValue, &right))
            return E_INVALIDARG;

        const bool leftFolder = left.node != VirtualShellNode::File;
        const bool rightFolder = right.node != VirtualShellNode::File;
        int comparison = 0;
        if (leftFolder != rightFolder)
            comparison = leftFolder ? -1 : 1;
        else
        {
            // Column zero is the canonical display-name ordering.  Unknown
            // columns retain a stable filesystem ordering rather than
            // returning E_NOTIMPL and breaking shell list controls.
            const UINT column = LOWORD(columnAndFlags);
            const std::wstring leftText = column == 0
                ? ShellDisplayName(left.node, left.path) : std::wstring(left.path);
            const std::wstring rightText = column == 0
                ? ShellDisplayName(right.node, right.path) : std::wstring(right.path);
            comparison = _wcsicmp(leftText.c_str(), rightText.c_str());
            if (!comparison) comparison = wcscmp(leftText.c_str(), rightText.c_str());
        }
        const SHORT order = comparison < 0 ? static_cast<SHORT>(-1) :
            (comparison > 0 ? static_cast<SHORT>(1) : static_cast<SHORT>(0));
        return static_cast<HRESULT>(static_cast<USHORT>(order));
    }
    HRESULT STDMETHODCALLTYPE FolderCreateViewObject(void*, HWND, REFIID, void**) { return E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE FolderGetAttributesOf(void*, UINT count, PVOID const* items, DWORD* attributes)
    {
        if (!attributes) return E_POINTER;
        constexpr DWORD SfgaoFolder = 0x20000000u;
        constexpr DWORD SfgaoFileSystem = 0x40000000u;
        DWORD supported = SfgaoFolder | SfgaoFileSystem;
        if (count && items)
        {
            VirtualPidlData item = {};
            if (!ReadVirtualPidl(items[0], &item)) return E_INVALIDARG;
            if (item.node == VirtualShellNode::File) supported &= ~SfgaoFolder;
            if (item.node == VirtualShellNode::Desktop || item.node == VirtualShellNode::Computer)
                supported &= ~SfgaoFileSystem;
        }
        *attributes &= supported;
        return S_OK;
    }

    std::wstring ParentGuestPath(const std::wstring& path)
    {
        if (path.empty()) return std::wstring();
        std::wstring normalized = path;
        while (normalized.size() > 3 &&
            (normalized.back() == L'\\' || normalized.back() == L'/'))
        {
            normalized.pop_back();
        }
        const size_t separator = normalized.find_last_of(L"\\/");
        if (separator == std::wstring::npos) return std::wstring();
        if (separator == 2 && normalized.size() >= 3) return normalized.substr(0, 3);
        return normalized.substr(0, separator);
    }

    std::wstring FormatGuestFileTime(const FILETIME& value)
    {
        if (value.dwLowDateTime == 0 && value.dwHighDateTime == 0)
            return L"Not available";
        FILETIME local{};
        SYSTEMTIME time{};
        if (!Win32Bridge::Bridge::BridgeFileTimeToLocalFileTime(&value, &local) ||
            !Win32Bridge::Bridge::BridgeFileTimeToSystemTime(&local, &time))
        {
            return L"Not available";
        }
        wchar_t buffer[64]{};
        swprintf_s(buffer, L"%04u-%02u-%02u %02u:%02u:%02u",
            time.wYear, time.wMonth, time.wDay,
            time.wHour, time.wMinute, time.wSecond);
        return buffer;
    }

    std::wstring FormatGuestAttributes(DWORD attributes)
    {
        if (attributes == INVALID_FILE_ATTRIBUTES) return L"Not available";
        struct AttributeName final { DWORD flag; const wchar_t* name; };
        constexpr AttributeName names[] =
        {
            { FILE_ATTRIBUTE_READONLY, L"Read-only" },
            { FILE_ATTRIBUTE_HIDDEN, L"Hidden" },
            { FILE_ATTRIBUTE_SYSTEM, L"System" },
            { FILE_ATTRIBUTE_DIRECTORY, L"Directory" },
            { FILE_ATTRIBUTE_ARCHIVE, L"Archive" },
            { FILE_ATTRIBUTE_TEMPORARY, L"Temporary" },
            { FILE_ATTRIBUTE_COMPRESSED, L"Compressed" },
            { FILE_ATTRIBUTE_ENCRYPTED, L"Encrypted" },
        };
        std::wstring result;
        for (const auto& entry : names)
        {
            if ((attributes & entry.flag) == 0) continue;
            if (!result.empty()) result += L", ";
            result += entry.name;
        }
        return result.empty() ? L"Normal" : result;
    }

    struct VirtualItemMetadata final
    {
        DWORD attributes = INVALID_FILE_ATTRIBUTES;
        ULONGLONG size = 0;
        FILETIME creation{};
        FILETIME access{};
        FILETIME write{};
        bool hasFindData = false;
    };

    VirtualItemMetadata ReadVirtualItemMetadata(const VirtualPidlData& item)
    {
        VirtualItemMetadata metadata;
        if (item.path[0] == L'\0') return metadata;
        metadata.attributes = Win32Bridge::Bridge::BridgeGetFileAttributesW(item.path);
        if (item.node == VirtualShellNode::Drive) return metadata;

        WIN32_FIND_DATAW data{};
        HANDLE search = Win32Bridge::Bridge::BridgeFindFirstFileW(item.path, &data);
        if (search == INVALID_HANDLE_VALUE) return metadata;
        Win32Bridge::Bridge::BridgeFindClose(search);
        metadata.attributes = data.dwFileAttributes;
        metadata.size = (static_cast<ULONGLONG>(data.nFileSizeHigh) << 32) |
            data.nFileSizeLow;
        metadata.creation = data.ftCreationTime;
        metadata.access = data.ftLastAccessTime;
        metadata.write = data.ftLastWriteTime;
        metadata.hasFindData = true;
        return metadata;
    }

    std::wstring VirtualItemType(const VirtualPidlData& item)
    {
        switch (item.node)
        {
        case VirtualShellNode::Desktop: return L"Virtual desktop";
        case VirtualShellNode::Computer: return L"Computer";
        case VirtualShellNode::Drive: return L"Local disk";
        case VirtualShellNode::Directory: return L"File folder";
        default: return L"File";
        }
    }

    HRESULT ShowVirtualItemProperties(
        HWND owner,
        const std::vector<VirtualPidlData>& items)
    {
        if (items.empty()) return E_INVALIDARG;

        std::vector<std::pair<std::wstring, std::wstring>> values;
        if (items.size() == 1)
        {
            const VirtualPidlData& item = items.front();
            const VirtualItemMetadata metadata = ReadVirtualItemMetadata(item);
            values.emplace_back(L"Name", ShellDisplayName(item.node, item.path));
            values.emplace_back(L"Type", VirtualItemType(item));
            if (item.path[0] != L'\0')
            {
                values.emplace_back(L"Location", item.node == VirtualShellNode::Drive
                    ? std::wstring(L"Computer")
                    : ParentGuestPath(item.path));
                values.emplace_back(L"Path", item.path);
            }
            if (item.node == VirtualShellNode::File)
                values.emplace_back(L"Size", metadata.hasFindData
                    ? std::to_wstring(metadata.size) + L" bytes"
                    : std::wstring(L"Not available"));
            if (metadata.hasFindData)
            {
                values.emplace_back(L"Created", FormatGuestFileTime(metadata.creation));
                values.emplace_back(L"Modified", FormatGuestFileTime(metadata.write));
                values.emplace_back(L"Accessed", FormatGuestFileTime(metadata.access));
            }
            if (item.path[0] != L'\0')
                values.emplace_back(L"Attributes", FormatGuestAttributes(metadata.attributes));
        }
        else
        {
            ULONGLONG totalSize = 0;
            UINT fileCount = 0;
            UINT folderCount = 0;
            UINT unavailableSizeCount = 0;
            std::wstring commonLocation;
            bool sameLocation = true;
            for (const VirtualPidlData& item : items)
            {
                const VirtualItemMetadata metadata = ReadVirtualItemMetadata(item);
                if (item.node == VirtualShellNode::File)
                {
                    ++fileCount;
                    if (metadata.hasFindData)
                    {
                        if (ULLONG_MAX - totalSize >= metadata.size) totalSize += metadata.size;
                        else totalSize = ULLONG_MAX;
                    }
                    else
                    {
                        ++unavailableSizeCount;
                    }
                }
                else
                {
                    ++folderCount;
                }
                const std::wstring location = ParentGuestPath(item.path);
                if (commonLocation.empty()) commonLocation = location;
                else if (_wcsicmp(commonLocation.c_str(), location.c_str()) != 0) sameLocation = false;
            }
            values.emplace_back(L"Selected items", std::to_wstring(items.size()));
            values.emplace_back(L"Files", std::to_wstring(fileCount));
            values.emplace_back(L"Folders", std::to_wstring(folderCount));
            if (sameLocation && !commonLocation.empty())
                values.emplace_back(L"Location", commonLocation);
            values.emplace_back(L"Combined file size", unavailableSizeCount == 0
                ? std::to_wstring(totalSize) + L" bytes"
                : std::wstring(L"Not available"));
        }

        std::vector<Win32Bridge::Bridge::GuestPropertyFieldDescriptor> fields;
        fields.reserve(values.size());
        for (const auto& value : values)
        {
            Win32Bridge::Bridge::GuestPropertyFieldDescriptor field;
            field.name = value.first.c_str();
            field.value = value.second.c_str();
            fields.push_back(field);
        }

        const std::wstring caption = items.size() == 1
            ? ShellDisplayName(items.front().node, items.front().path) + L" Properties"
            : std::to_wstring(items.size()) + L" Items Properties";
        Win32Bridge::Bridge::GuestPropertyPageDescriptor page;
        page.title = L"General";
        page.fields = fields.data();
        page.fieldCount = static_cast<UINT>(fields.size());
        Win32Bridge::Bridge::GuestPropertySheetDescriptor sheet;
        sheet.parent = owner;
        sheet.caption = caption.c_str();
        sheet.pages = &page;
        sheet.pageCount = 1;
        sheet.flags = 0x00000080u; // PSH_NOAPPLYNOW: metadata is read-only.

        Win32Bridge::Bridge::RuntimeDiagnostics::Record(
            L"SHELL: invoking virtual properties for " +
            std::to_wstring(items.size()) + L" item(s).");
        return Win32Bridge::Bridge::ShowGuestPropertySheet(sheet) == -1 ? E_FAIL : S_OK;
    }

    HRESULT STDMETHODCALLTYPE ContextQueryInterface(void* self, REFIID iid, void** object)
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (!IsEqualGUID(iid, IID_IUnknown) && !IsEqualGUID(iid, VirtualIidContextMenu))
            return E_NOINTERFACE;
        auto* value = static_cast<VirtualContextMenu*>(self);
        ++value->references;
        *object = value;
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE ContextAddRef(void* self)
    {
        return ++static_cast<VirtualContextMenu*>(self)->references;
    }

    ULONG STDMETHODCALLTYPE ContextRelease(void* self)
    {
        auto* value = static_cast<VirtualContextMenu*>(self);
        const ULONG remaining = --value->references;
        if (!remaining) delete value;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE ContextQueryContextMenu(
        void*, HMENU menu, UINT insertionIndex,
        UINT firstCommand, UINT lastCommand, UINT flags)
    {
        constexpr UINT CmfDefaultOnly = 0x00000001u;
        constexpr UINT CmfNoVerbs = 0x00000008u;
        constexpr UINT MiimId = 0x00000002u;
        constexpr UINT MiimString = 0x00000040u;
        constexpr UINT MiimFtype = 0x00000100u;
        if (!menu) return E_INVALIDARG;
        if ((flags & (CmfDefaultOnly | CmfNoVerbs)) != 0) return S_OK;
        if (firstCommand > lastCommand) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);

        const int existing = Win32Bridge::Bridge::BridgeGetMenuItemCount(menu);
        if (existing < 0) return E_INVALIDARG;
        GuestMenuItemInfoW item{};
        item.size = sizeof(item);
        item.mask = MiimId | MiimString | MiimFtype;
        item.identifier = firstCommand;
        item.text = const_cast<LPWSTR>(L"Properties");
        item.textLength = 10;
        if (!Win32Bridge::Bridge::BridgeInsertMenuItemW(
                menu, insertionIndex, TRUE, &item))
        {
            return E_FAIL;
        }
        Win32Bridge::Bridge::RuntimeDiagnostics::Record(
            L"SHELL: IContextMenu added the properties command.");
        return static_cast<HRESULT>(1); // One command identifier consumed.
    }

    HRESULT STDMETHODCALLTYPE ContextInvokeCommand(void* self, const void* commandInfo)
    {
        constexpr DWORD CmicMaskUnicode = 0x00004000u;
        if (!commandInfo) return E_POINTER;
        const auto* command = static_cast<const GuestInvokeCommandInfo*>(commandInfo);
        if (command->size < sizeof(GuestInvokeCommandInfo)) return E_INVALIDARG;

        bool properties = false;
        const ULONG_PTR verbValue = reinterpret_cast<ULONG_PTR>(command->verb);
        if ((verbValue >> 16) == 0)
        {
            properties = static_cast<UINT>(verbValue & 0xffffu) == 0;
        }
        else if (command->verb)
        {
            properties = _stricmp(command->verb, "properties") == 0;
        }
        if (!properties && (command->mask & CmicMaskUnicode) != 0 &&
            command->size >= sizeof(GuestInvokeCommandInfoEx))
        {
            const auto* extended = static_cast<const GuestInvokeCommandInfoEx*>(commandInfo);
            const ULONG_PTR wideVerbValue = reinterpret_cast<ULONG_PTR>(extended->verbWide);
            properties = wideVerbValue > 0xffff && extended->verbWide &&
                _wcsicmp(extended->verbWide, L"properties") == 0;
        }
        if (!properties) return E_INVALIDARG;

        auto* context = static_cast<VirtualContextMenu*>(self);
        return ShowVirtualItemProperties(command->owner ? command->owner : context->owner,
            context->items);
    }

    HRESULT STDMETHODCALLTYPE ContextGetCommandString(
        void*, UINT_PTR command, UINT flags, UINT*, LPSTR buffer, UINT characterCount)
    {
        if (command != 0) return E_INVALIDARG;
        const UINT request = flags & 0x00000007u;
        if (request == 2 || request == 6) return S_OK; // GCS_VALIDATEA/W.
        if (!buffer || characterCount == 0) return E_POINTER;

        if (request == 4 || request == 5) // GCS_VERBW / GCS_HELPTEXTW.
        {
            const wchar_t* text = request == 4
                ? L"properties"
                : L"Displays properties for the selected virtual item.";
            wcsncpy_s(reinterpret_cast<wchar_t*>(buffer), characterCount, text, _TRUNCATE);
            return S_OK;
        }
        if (request == 0 || request == 1) // GCS_VERBA / GCS_HELPTEXTA.
        {
            const char* text = request == 0
                ? "properties"
                : "Displays properties for the selected virtual item.";
            strncpy_s(buffer, characterCount, text, _TRUNCATE);
            return S_OK;
        }
        return E_INVALIDARG;
    }

    HRESULT STDMETHODCALLTYPE FolderGetUiObjectOf(
        void*, HWND owner, UINT count, PVOID const* items,
        REFIID iid, UINT*, void** object)
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (!IsEqualGUID(iid, IID_IUnknown) && !IsEqualGUID(iid, VirtualIidContextMenu))
            return E_NOINTERFACE;
        if (count == 0 || !items) return E_INVALIDARG;

        std::vector<VirtualPidlData> selection;
        selection.reserve(count);
        for (UINT index = 0; index < count; ++index)
        {
            VirtualPidlData item{};
            if (!ReadVirtualPidl(items[index], &item)) return E_INVALIDARG;
            selection.push_back(item);
        }
        auto* context = CreateVirtualContextMenu(owner, std::move(selection));
        if (!context) return E_OUTOFMEMORY;
        *object = context;
        Win32Bridge::Bridge::RuntimeDiagnostics::Record(
            L"SHELL: IShellFolder::GetUIObjectOf returned a virtual IContextMenu.");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE FolderGetDisplayNameOf(void*, PVOID item, DWORD, PVOID result)
    {
        if (!result) return E_POINTER;
        VirtualPidlData itemData = {};
        if (!ReadVirtualPidl(item, &itemData)) return E_INVALIDARG;
        // STRRET_WSTR is a UINT followed by a CoTaskMem-owned wide pointer on
        // x64.  Keep the layout local because UWP does not expose shell types.
        struct GuestStrRet { UINT type; UINT reserved; LPWSTR value; };
        auto* output = static_cast<GuestStrRet*>(result);
        const std::wstring display = ShellDisplayName(itemData.node, itemData.path);
        const size_t bytes = (display.size() + 1) * sizeof(wchar_t);
        auto* copy = static_cast<LPWSTR>(Win32Bridge::Bridge::BridgeCoTaskMemAlloc(bytes));
        if (!copy) return E_OUTOFMEMORY;
        memcpy(copy, display.c_str(), bytes);
        output->type = 0; // STRRET_WSTR
        output->reserved = 0;
        output->value = copy;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE FolderSetNameOf(void*, HWND, PVOID itemValue,
        LPCWSTR requestedName, DWORD, PVOID* renamedItem)
    {
        if (renamedItem) *renamedItem = nullptr;
        if (!requestedName || !*requestedName) return E_INVALIDARG;
        VirtualPidlData item{};
        if (!ReadVirtualPidl(itemValue, &item) || item.path[0] == L'\0' ||
            item.node == VirtualShellNode::Desktop ||
            item.node == VirtualShellNode::Computer ||
            item.node == VirtualShellNode::Drive)
            return E_INVALIDARG;

        std::wstring destination;
        if (wcschr(requestedName, L'\\') || wcschr(requestedName, L'/') ||
            (wcslen(requestedName) >= 2 && requestedName[1] == L':'))
            destination = requestedName;
        else
            destination = JoinGuestPath(ParentGuestPath(item.path), requestedName);
        if (!Win32Bridge::Bridge::BridgeMoveFileExW(item.path,
            destination.c_str(), 0))
            return HRESULT_FROM_WIN32(Win32Bridge::Bridge::BridgeGetLastError());

        if (renamedItem)
        {
            *renamedItem = CreateVirtualPidl(item.node, destination.c_str());
            if (!*renamedItem) return E_OUTOFMEMORY;
        }
        Win32Bridge::Bridge::RuntimeDiagnostics::Record(
            L"SHELL: renamed a virtual namespace item to '" + destination + L"'.");
        return S_OK;
    }

    const EnumIdListVTable g_virtualEnumIdListVTable =
    {
        EnumQueryInterface, EnumAddRef, EnumRelease, EnumNext, EnumSkip, EnumReset, EnumClone
    };
    const ShellFolderVTable g_virtualShellFolderVTable =
    {
        FolderQueryInterface, FolderAddRef, FolderRelease, FolderParseDisplayName, FolderEnumObjects,
        FolderBindToObject, FolderBindToStorage, FolderCompareIds, FolderCreateViewObject,
        FolderGetAttributesOf, FolderGetUiObjectOf, FolderGetDisplayNameOf, FolderSetNameOf
    };
    const ContextMenuVTable g_virtualContextMenuVTable =
    {
        ContextQueryInterface, ContextAddRef, ContextRelease,
        ContextQueryContextMenu, ContextInvokeCommand, ContextGetCommandString
    };

    VirtualEnumIdList* CreateVirtualEnumIdList(std::vector<VirtualPidlData> items)
    {
        auto* value = new (std::nothrow) VirtualEnumIdList{};
        if (value)
        {
            value->vtable = &g_virtualEnumIdListVTable;
            value->items = std::move(items);
        }
        return value;
    }

    VirtualShellFolder* CreateVirtualShellFolder(VirtualShellNode node, const std::wstring& path)
    {
        auto* value = new (std::nothrow) VirtualShellFolder{};
        if (value)
        {
            value->vtable = &g_virtualShellFolderVTable;
            value->node = node;
            value->path = path;
        }
        return value;
    }

    VirtualContextMenu* CreateVirtualContextMenu(
        HWND owner, std::vector<VirtualPidlData> items)
    {
        auto* value = new (std::nothrow) VirtualContextMenu{};
        if (value)
        {
            value->vtable = &g_virtualContextMenuVTable;
            value->owner = owner;
            value->items = std::move(items);
        }
        return value;
    }

    std::vector<std::wstring> ReadGuestPathList(LPCWSTR paths)
    {
        std::vector<std::wstring> values;
        if (!paths)
        {
            return values;
        }
        for (const wchar_t* current = paths; *current != L'\0'; current += wcslen(current) + 1)
        {
            values.emplace_back(current);
            if (values.size() >= 256)
            {
                break;
            }
        }
        return values;
    }

    std::wstring FileNameFromGuestPath(const std::wstring& path)
    {
        const size_t separator = path.find_last_of(L"\\/");
        return separator == std::wstring::npos ? path : path.substr(separator + 1);
    }

    std::wstring JoinGuestPath(const std::wstring& folder, const std::wstring& name)
    {
        if (folder.empty())
        {
            return name;
        }
        return (folder.back() == L'\\' || folder.back() == L'/')
            ? folder + name
            : folder + L"\\" + name;
    }

    std::wstring FileOperationTarget(const std::wstring& source, const std::wstring& requested, bool multipleSources)
    {
        const DWORD attributes = requested.empty()
            ? INVALID_FILE_ATTRIBUTES
            : Win32Bridge::Bridge::BridgeGetFileAttributesW(requested.c_str());
        const bool directoryTarget = multipleSources ||
            (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) ||
            (!requested.empty() && (requested.back() == L'\\' || requested.back() == L'/'));
        return directoryTarget ? JoinGuestPath(requested, FileNameFromGuestPath(source)) : requested;
    }

    bool CopyGuestTree(const std::wstring& source, const std::wstring& destination, unsigned depth)
    {
        if (depth > 64)
        {
            Win32Bridge::Bridge::BridgeSetLastError(ERROR_DIRECTORY);
            return false;
        }
        const DWORD attributes = Win32Bridge::Bridge::BridgeGetFileAttributesW(source.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES)
        {
            return false;
        }
        if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            return Win32Bridge::Bridge::BridgeCopyFileExW(
                source.c_str(), destination.c_str(), nullptr, nullptr, nullptr, 0) != FALSE;
        }

        if (!Win32Bridge::Bridge::BridgeCreateDirectoryW(destination.c_str(), nullptr) &&
            Win32Bridge::Bridge::BridgeGetLastError() != ERROR_ALREADY_EXISTS)
        {
            return false;
        }
        WIN32_FIND_DATAW entry = {};
        const std::wstring pattern = JoinGuestPath(source, L"*");
        HANDLE enumeration = Win32Bridge::Bridge::BridgeFindFirstFileW(pattern.c_str(), &entry);
        if (enumeration == INVALID_HANDLE_VALUE)
        {
            // A directory with no children is still a successful copy.
            return Win32Bridge::Bridge::BridgeGetLastError() == ERROR_FILE_NOT_FOUND;
        }
        bool copied = true;
        do
        {
            if (wcscmp(entry.cFileName, L".") != 0 && wcscmp(entry.cFileName, L"..") != 0)
            {
                copied = CopyGuestTree(
                    JoinGuestPath(source, entry.cFileName),
                    JoinGuestPath(destination, entry.cFileName),
                    depth + 1);
            }
        } while (copied && Win32Bridge::Bridge::BridgeFindNextFileW(enumeration, &entry));
        const DWORD enumerationError = Win32Bridge::Bridge::BridgeGetLastError();
        Win32Bridge::Bridge::BridgeFindClose(enumeration);
        return copied && (enumerationError == ERROR_NO_MORE_FILES || enumerationError == ERROR_SUCCESS);
    }

    bool DeleteGuestTree(const std::wstring& path, unsigned depth)
    {
        if (depth > 64)
        {
            Win32Bridge::Bridge::BridgeSetLastError(ERROR_DIRECTORY);
            return false;
        }
        const DWORD attributes = Win32Bridge::Bridge::BridgeGetFileAttributesW(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES)
        {
            return false;
        }
        if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            return Win32Bridge::Bridge::BridgeDeleteFileW(path.c_str()) != FALSE;
        }

        WIN32_FIND_DATAW entry = {};
        const std::wstring pattern = JoinGuestPath(path, L"*");
        HANDLE enumeration = Win32Bridge::Bridge::BridgeFindFirstFileW(pattern.c_str(), &entry);
        if (enumeration != INVALID_HANDLE_VALUE)
        {
            bool removed = true;
            do
            {
                if (wcscmp(entry.cFileName, L".") != 0 && wcscmp(entry.cFileName, L"..") != 0)
                {
                    removed = DeleteGuestTree(JoinGuestPath(path, entry.cFileName), depth + 1);
                }
            } while (removed && Win32Bridge::Bridge::BridgeFindNextFileW(enumeration, &entry));
            const DWORD enumerationError = Win32Bridge::Bridge::BridgeGetLastError();
            Win32Bridge::Bridge::BridgeFindClose(enumeration);
            if (!removed || (enumerationError != ERROR_NO_MORE_FILES && enumerationError != ERROR_SUCCESS))
            {
                return false;
            }
        }
        else if (Win32Bridge::Bridge::BridgeGetLastError() != ERROR_FILE_NOT_FOUND)
        {
            return false;
        }
        return Win32Bridge::Bridge::BridgeRemoveDirectoryW(path.c_str()) != FALSE;
    }
}

PVOID WINAPI Win32Bridge::Bridge::BridgeSHBrowseForFolderW(PVOID browseInfoValue)
{
    struct GuestBrowseInfoW final
    {
        HWND owner;
        PVOID root;
        LPWSTR displayName;
        LPCWSTR title;
        UINT flags;
        INT_PTR (CALLBACK* callback)(HWND, UINT, LPARAM, LPARAM);
        LPARAM parameter;
        int image;
    };
    static_assert(sizeof(GuestBrowseInfoW) == 64, "BROWSEINFOW x64 guest ABI mismatch");

    auto* browseInfo = static_cast<GuestBrowseInfoW*>(browseInfoValue);
    if (!browseInfo)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    std::wstring initialDirectory;
    VirtualPidlData root{};
    if (browseInfo->root && ReadVirtualPidl(browseInfo->root, &root) &&
        (root.node == VirtualShellNode::Drive || root.node == VirtualShellNode::Directory))
        initialDirectory = root.path;
    if (initialDirectory.empty())
    {
        GuestStorageContext* storage = CurrentGuestStorageContext();
        initialDirectory = storage ? storage->CurrentDirectory() : L"C:\\";
    }

    GuestFileDialogDescriptor descriptor;
    descriptor.owner = browseInfo->owner;
    descriptor.title = browseInfo->title;
    descriptor.initialDirectory = initialDirectory.c_str();
    descriptor.folderDialog = TRUE;

    std::wstring selected;
    DWORD ignoredFilter = 1;
    if (!ShowGuestFileDialog(descriptor, &selected, &ignoredFilter))
        return nullptr;
    if (selected.size() >= MAX_PATH)
    {
        BridgeSetLastError(ERROR_FILENAME_EXCED_RANGE);
        return nullptr;
    }

    if (browseInfo->displayName)
    {
        const size_t separator = selected.find_last_of(L"\\/");
        const std::wstring display = separator == std::wstring::npos
            ? selected : selected.substr(separator + 1);
        wcsncpy_s(browseInfo->displayName, MAX_PATH, display.c_str(), _TRUNCATE);
    }
    RuntimeDiagnostics::Record(L"SHELL: SHBrowseForFolderW selected virtual folder '" +
        selected + L"'.");
    BridgeSetLastError(ERROR_SUCCESS);
    return CreateVirtualPidl(VirtualShellNode::Directory, selected.c_str());
}

DWORD_PTR WINAPI Win32Bridge::Bridge::BridgeSHGetFileInfoW(LPCWSTR path, DWORD attributes, PVOID info, UINT size, UINT flags)
{
    if (!info || size < offsetof(GuestShellFileInfoW, displayName))
    {
        return 0;
    }
    constexpr UINT ShgfiPidl = 0x000000008;
    auto* result = static_cast<GuestShellFileInfoW*>(info);
    ZeroMemory(result, (std::min)(static_cast<size_t>(size), sizeof(*result)));
    std::wstring display;
    bool directory = false;
    if (flags & ShgfiPidl)
    {
        VirtualPidlData item = {};
        if (!ReadVirtualPidl(const_cast<LPWSTR>(path), &item))
        {
            RuntimeDiagnostics::Record(L"SHELL: SHGetFileInfoW rejected a non-bridge PIDL.");
            return 0;
        }
        display = ShellDisplayName(item.node, item.path);
        directory = item.node != VirtualShellNode::File;
        result->attributes = attributes != 0 ? attributes :
            (directory ? FILE_ATTRIBUTE_DIRECTORY : BridgeGetFileAttributesW(item.path));
    }
    else
    {
        result->attributes = attributes != 0 ? attributes :
            (path ? BridgeGetFileAttributesW(path) : FILE_ATTRIBUTE_NORMAL);
        display = path && *path ? FileNameFromGuestPath(path) : std::wstring(L"Computer");
        if (display.empty() && path) display = path;
        directory = result->attributes != INVALID_FILE_ATTRIBUTES &&
            (result->attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
    if (size >= offsetof(GuestShellFileInfoW, displayName) + sizeof(result->displayName))
        wcsncpy_s(result->displayName, _countof(result->displayName), display.c_str(), _TRUNCATE);
    if (size >= offsetof(GuestShellFileInfoW, typeName) + sizeof(result->typeName))
        wcsncpy_s(result->typeName, _countof(result->typeName),
            directory ? L"File folder" : L"File", _TRUNCATE);
    DWORD_PTR returnValue = 1;
    if ((flags & (ShgfiIcon | ShgfiSysIconIndex)) != 0)
    {
        ShellImageList* images = EnsureShellImages((flags & ShgfiSmallIcon) != 0);
        if (!images) return 0;
        result->iconIndex = directory ? 1 : 0;
        if ((flags & ShgfiIcon) != 0)
        {
            result->icon = reinterpret_cast<HICON>(BridgeCopyImage(
                directory ? images->folder : images->file, IMAGE_ICON, 0, 0, 0));
            if (!result->icon) return 0;
        }
        if ((flags & ShgfiSysIconIndex) != 0)
            returnValue = reinterpret_cast<DWORD_PTR>(images->handle);
    }
    RuntimeDiagnostics::Record(flags & ShgfiPidl
        ? L"SHELL: SHGetFileInfoW resolved bridge PIDL metadata."
        : L"SHELL: SHGetFileInfoW resolved virtual path metadata.");
    return returnValue;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSHGetPathFromIDListW(PVOID itemIdList, LPWSTR path)
{
    VirtualPidlData item = {};
    if (!path || !ReadVirtualPidl(itemIdList, &item) ||
        (item.node != VirtualShellNode::Drive && item.node != VirtualShellNode::Directory &&
            item.node != VirtualShellNode::File))
    {
        if (path) path[0] = L'\0';
        RuntimeDiagnostics::Record(L"SHELL: SHGetPathFromIDListW rejected a non-bridge PIDL.");
        return FALSE;
    }
    wcscpy_s(path, MAX_PATH, item.path);
    RuntimeDiagnostics::Record(L"SHELL: SHGetPathFromIDListW returned a virtual path.");
    return TRUE;
}

UINT WINAPI Win32Bridge::Bridge::BridgeExtractIconExW(
    LPCWSTR fileName, int iconIndex, HICON* largeIcons, HICON* smallIcons, UINT iconCount)
{
    if (largeIcons) for (UINT index = 0; index < iconCount; ++index) largeIcons[index] = nullptr;
    if (smallIcons) for (UINT index = 0; index < iconCount; ++index) smallIcons[index] = nullptr;
    GuestStorageContext* storage = CurrentGuestStorageContext();
    std::vector<BYTE> file;
    DWORD error = ERROR_SUCCESS;
    if (!fileName || !storage || !storage->ReadAllBytes(fileName, &file, &error)) return 0;
    MappedPeImage mapped;
    std::wstring mapError;
    if (!PeMapper::Materialize(file.data(), file.size(), &mapped, &mapError)) return 0;
    GuestResourceScope scope(mapped.bytes.data(), mapped.bytes.size());
    std::vector<GuestResourceIdentifier> names;
    if (EnumerateGuestResourceNames(nullptr, MAKEINTRESOURCEW(14), &names) != GuestResourceStatus::Success)
        return 0;
    if (iconIndex == -1 && !largeIcons && !smallIcons) return static_cast<UINT>(names.size());
    size_t first = iconIndex >= 0 ? static_cast<size_t>(iconIndex) : 0;
    if (iconIndex < -1)
    {
        const WORD requested = static_cast<WORD>(-iconIndex);
        const auto found = std::find_if(names.begin(), names.end(), [requested](const GuestResourceIdentifier& name)
            { return name.ordinal && name.id == requested; });
        if (found == names.end()) return 0;
        first = static_cast<size_t>(std::distance(names.begin(), found));
    }
    if (first >= names.size() || iconCount == 0) return 0;
    const UINT available = static_cast<UINT>((std::min)(static_cast<size_t>(iconCount), names.size() - first));
    UINT extracted = 0;
    for (UINT output = 0; output < available; ++output)
    {
        const GuestResourceIdentifier& name = names[first + output];
        const LPCWSTR resource = name.ordinal ? MAKEINTRESOURCEW(name.id) : name.text.c_str();
        HICON large = largeIcons ? reinterpret_cast<HICON>(BridgeLoadImageW(
            nullptr, resource, IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR)) : nullptr;
        HICON smallIcon = smallIcons ? reinterpret_cast<HICON>(BridgeLoadImageW(
            nullptr, resource, IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR)) : nullptr;
        if ((largeIcons && !large) || (smallIcons && !smallIcon))
        {
            if (large) BridgeDestroyIcon(large);
            if (smallIcon) BridgeDestroyIcon(smallIcon);
            break;
        }
        if (largeIcons) largeIcons[output] = large;
        if (smallIcons) smallIcons[output] = smallIcon;
        ++extracted;
    }
    return extracted;
}

UINT WINAPI Win32Bridge::Bridge::BridgeExtractIconExA(
    LPCSTR fileName, int iconIndex, HICON* largeIcons, HICON* smallIcons, UINT iconCount)
{
    if (!fileName) return 0;
    const int required = MultiByteToWideChar(CP_ACP, 0, fileName, -1, nullptr, 0);
    if (required <= 0) return 0;
    std::wstring wide(static_cast<size_t>(required), L'\0');
    if (MultiByteToWideChar(CP_ACP, 0, fileName, -1, &wide[0], required) != required) return 0;
    wide.resize(static_cast<size_t>(required - 1));
    return BridgeExtractIconExW(wide.c_str(), iconIndex, largeIcons, smallIcons, iconCount);
}
HRESULT WINAPI Win32Bridge::Bridge::BridgeSHGetDesktopFolder(PVOID* desktopFolder)
{
    if (!desktopFolder)
    {
        return E_POINTER;
    }
    *desktopFolder = CreateVirtualShellFolder();
    if (!*desktopFolder)
    {
        return E_OUTOFMEMORY;
    }
    RuntimeDiagnostics::Record(L"SHELL: SHGetDesktopFolder returned the Desktop namespace root.");
    return S_OK;
}
HRESULT WINAPI Win32Bridge::Bridge::BridgeSHGetSpecialFolderLocation(HWND, int folder, PVOID* itemIdList)
{
    if (!itemIdList)
    {
        return E_INVALIDARG;
    }
    VirtualShellNode node = VirtualShellNode::Directory;
    wchar_t path[MAX_PATH]{};
    switch (folder & 0xff)
    {
    case CsidlDesktop:
        node = VirtualShellNode::Desktop;
        break;
    case CsidlDrives:
        node = VirtualShellNode::Computer;
        break;
    default:
        const HRESULT status = BridgeSHGetFolderPathW(nullptr, folder, nullptr, 0, path);
        if (FAILED(status)) { *itemIdList = nullptr; return status; }
        break;
    }
    *itemIdList = CreateVirtualPidl(node, path);
    if (!*itemIdList)
    {
        return E_OUTOFMEMORY;
    }
    RuntimeDiagnostics::Record(L"SHELL: SHGetSpecialFolderLocation returned a typed bridge PIDL.");
    return S_OK;
}
BOOL WINAPI Win32Bridge::Bridge::BridgeSHGetSpecialFolderPathW(HWND owner, LPWSTR path, int folder, BOOL create)
{
    constexpr int createFlag = 0x8000;
    return SUCCEEDED(BridgeSHGetFolderPathW(owner, folder | (create ? createFlag : 0), nullptr, 0, path));
}
int WINAPI Win32Bridge::Bridge::BridgeSHFileOperationW(PVOID operation)
{
    auto* request = static_cast<GuestShellFileOperationW*>(operation);
    if (!request || !request->from)
    {
        return ERROR_INVALID_PARAMETER;
    }
    request->anyOperationsAborted = FALSE;
    request->nameMappings = nullptr;
    const std::vector<std::wstring> sources = ReadGuestPathList(request->from);
    const std::vector<std::wstring> destinations = ReadGuestPathList(request->to);
    if (sources.empty())
    {
        return ERROR_INVALID_PARAMETER;
    }
    if ((request->operation == ShellFileCopy || request->operation == ShellFileMove ||
        request->operation == ShellFileRename) && destinations.empty())
    {
        return ERROR_INVALID_PARAMETER;
    }

    RuntimeDiagnostics::Record(L"SHELL: virtual SHFileOperationW requested.");
    for (size_t index = 0; index < sources.size(); ++index)
    {
        const std::wstring& source = sources[index];
        const std::wstring& destination = destinations.empty()
            ? std::wstring()
            : destinations[(std::min)(index, destinations.size() - 1)];
        const std::wstring target = FileOperationTarget(source, destination, sources.size() > 1);
        BOOL succeeded = FALSE;
        switch (request->operation)
        {
        case ShellFileCopy:
            succeeded = CopyGuestTree(source, target, 0) ? TRUE : FALSE;
            break;
        case ShellFileMove:
        case ShellFileRename:
            succeeded = BridgeMoveFileExW(source.c_str(), target.c_str(), 0);
            break;
        case ShellFileDelete:
            succeeded = DeleteGuestTree(source, 0) ? TRUE : FALSE;
            break;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
        }
        if (!succeeded)
        {
            const DWORD error = BridgeGetLastError();
            request->anyOperationsAborted = TRUE;
            RuntimeDiagnostics::Record(L"SHELL: virtual SHFileOperationW failed.");
            return error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : static_cast<int>(error);
        }
    }
    RuntimeDiagnostics::Record(L"SHELL: virtual SHFileOperationW completed.");
    return 0;
}
void WINAPI Win32Bridge::Bridge::BridgeSHChangeNotify(LONG, UINT, LPCVOID, LPCVOID) { }
BOOL WINAPI Win32Bridge::Bridge::BridgeShellExecuteExW(PVOID executeInfo)
{
    auto* request = static_cast<GuestShellExecuteInfoW*>(executeInfo);
    if (!request || request->structureSize < sizeof(GuestShellExecuteInfoW) ||
        !request->file || !*request->file)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    request->process = nullptr;
    request->resultInstance = reinterpret_cast<HINSTANCE>(
        ShellErrorFileNotFound);
    if (request->verb && *request->verb &&
        _wcsicmp(request->verb, L"open") != 0 &&
        _wcsicmp(request->verb, L"runas") != 0)
    {
        BridgeSetLastError(ERROR_NO_ASSOCIATION);
        request->resultInstance = reinterpret_cast<HINSTANCE>(
            ShellErrorNoAssociation);
        return FALSE;
    }

    const std::wstring executable(request->file);
    if (!IsExecutableShellTarget(executable))
    {
        BridgeSetLastError(ERROR_NO_ASSOCIATION);
        request->resultInstance = reinterpret_cast<HINSTANCE>(
            ShellErrorNoAssociation);
        return FALSE;
    }

    std::wstring commandLine = L"\"" + executable + L"\"";
    if (request->parameters && *request->parameters)
    {
        commandLine.push_back(L' ');
        commandLine.append(request->parameters);
    }
    std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    // STARTF_USESHOWWINDOW is absent from some reduced UWP SDK header sets,
    // although STARTUPINFO keeps the desktop ABI.  Keep the ABI value local
    // instead of making ShellExecute depend on that header surface.
    constexpr DWORD StartupUseShowWindow = 0x00000001u;
    startup.dwFlags = StartupUseShowWindow;
    startup.wShowWindow = static_cast<WORD>(request->showCommand);
    PROCESS_INFORMATION process{};
    const bool searchExecutable = executable.find_first_of(L"\\/:") == std::wstring::npos;
    if (!BridgeCreateProcessW(searchExecutable ? nullptr : executable.c_str(), mutableCommand.data(),
        nullptr, nullptr, FALSE, 0, nullptr, request->directory,
        &startup, &process))
    {
        const DWORD error = BridgeGetLastError();
        request->resultInstance = reinterpret_cast<HINSTANCE>(
            error == ERROR_FILE_NOT_FOUND
                ? ShellErrorFileNotFound : ShellErrorAccessDenied);
        return FALSE;
    }

    request->resultInstance = reinterpret_cast<HINSTANCE>(static_cast<INT_PTR>(33));
    if ((request->mask & SeeMaskNoCloseProcess) != 0)
        request->process = process.hProcess;
    else
        BridgeCloseHandle(process.hProcess);
    BridgeCloseHandle(process.hThread);
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

HINSTANCE WINAPI Win32Bridge::Bridge::BridgeShellExecuteW(
    HWND owner, LPCWSTR operation, LPCWSTR file, LPCWSTR parameters,
    LPCWSTR directory, INT showCommand)
{
    GuestShellExecuteInfoW request{};
    request.structureSize = sizeof(request);
    request.owner = owner;
    request.verb = operation;
    request.file = file;
    request.parameters = parameters;
    request.directory = directory;
    request.showCommand = showCommand;
    BridgeShellExecuteExW(&request);
    return request.resultInstance;
}

namespace
{
const wchar_t* DefaultFolderPath(int identifier)
{
    const wchar_t* value = nullptr;
    switch (identifier)
    {
    case 0:  // CSIDL_DESKTOP
    case 16: // CSIDL_DESKTOPDIRECTORY
        value = L"C:\\Users\\Default\\Desktop"; break;
    case 2:  // CSIDL_PROGRAMS
        value = L"C:\\Users\\Default\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs"; break;
    case 5:  // CSIDL_PERSONAL
        value = L"C:\\Users\\Default\\Documents"; break;
    case 6:  // CSIDL_FAVORITES
        value = L"C:\\Users\\Default\\Favorites"; break;
    case 7:  // CSIDL_STARTUP
        value = L"C:\\Users\\Default\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"; break;
    case 8:  // CSIDL_RECENT
        value = L"C:\\Users\\Default\\AppData\\Roaming\\Microsoft\\Windows\\Recent"; break;
    case 9:  // CSIDL_SENDTO
        value = L"C:\\Users\\Default\\AppData\\Roaming\\Microsoft\\Windows\\SendTo"; break;
    case 11: // CSIDL_STARTMENU
        value = L"C:\\Users\\Default\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu"; break;
    case 13: // CSIDL_MYMUSIC
        value = L"C:\\Users\\Default\\Music"; break;
    case 14: // CSIDL_MYVIDEO
        value = L"C:\\Users\\Default\\Videos"; break;
    case 20: // CSIDL_FONTS
        value = L"C:\\Windows\\Fonts"; break;
    case 22: // CSIDL_COMMON_STARTMENU
        value = L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu"; break;
    case 23: // CSIDL_COMMON_PROGRAMS
        value = L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs"; break;
    case 24: // CSIDL_COMMON_STARTUP
        value = L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"; break;
    case 25: // CSIDL_COMMON_DESKTOPDIRECTORY
        value = L"C:\\Users\\Public\\Desktop"; break;
    case 26: // CSIDL_APPDATA
        value = L"C:\\Users\\Default\\AppData\\Roaming"; break;
    case 28: // CSIDL_LOCAL_APPDATA
        value = L"C:\\Users\\Default\\AppData\\Local"; break;
    case 32: // CSIDL_INTERNET_CACHE
        value = L"C:\\Users\\Default\\AppData\\Local\\Microsoft\\Windows\\INetCache"; break;
    case 34: // CSIDL_HISTORY
        value = L"C:\\Users\\Default\\AppData\\Local\\Microsoft\\Windows\\History"; break;
    case 35: // CSIDL_COMMON_APPDATA
        value = L"C:\\ProgramData"; break;
    case 36: // CSIDL_WINDOWS
        value = L"C:\\Windows"; break;
    case 37: // CSIDL_SYSTEM
    case 41: // CSIDL_SYSTEMX86 (the guest platform is x64-only)
        value = L"C:\\Windows\\System32"; break;
    case 38: // CSIDL_PROGRAM_FILES
    case 42: // CSIDL_PROGRAM_FILESX86
        value = L"C:\\Program Files"; break;
    case 39: // CSIDL_MYPICTURES
        value = L"C:\\Users\\Default\\Pictures"; break;
    case 40: // CSIDL_PROFILE
        value = L"C:\\Users\\Default"; break;
    case 43: // CSIDL_PROGRAM_FILES_COMMON
    case 44: // CSIDL_PROGRAM_FILES_COMMONX86
        value = L"C:\\Program Files\\Common Files"; break;
    case 46: // CSIDL_COMMON_DOCUMENTS
        value = L"C:\\Users\\Public\\Documents"; break;
    case 53: // CSIDL_COMMON_MUSIC
        value = L"C:\\Users\\Public\\Music"; break;
    case 54: // CSIDL_COMMON_PICTURES
        value = L"C:\\Users\\Public\\Pictures"; break;
    case 55: // CSIDL_COMMON_VIDEO
        value = L"C:\\Users\\Public\\Videos"; break;
    case 21: // CSIDL_TEMPLATES
        value = L"C:\\Users\\Default\\AppData\\Roaming\\Microsoft\\Windows\\Templates"; break;
    case 45: // CSIDL_COMMON_TEMPLATES
        value = L"C:\\ProgramData\\Microsoft\\Windows\\Templates"; break;
    case 47: // CSIDL_COMMON_ADMINTOOLS
        value = L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Administrative Tools"; break;
    case 48: // CSIDL_ADMINTOOLS
        value = L"C:\\Users\\Default\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Administrative Tools"; break;
    default:
        break;
    }
    return value;
}

constexpr DWORD FolderCreate = 0x8000;
constexpr DWORD FolderDontVerify = 0x4000;
constexpr DWORD FolderAliasOnly = 0x80000000;

HRESULT VerifyGuestFolder(LPCWSTR path, DWORD flags)
{
    using namespace Win32Bridge::Bridge;
    if (flags & FolderAliasOnly) return E_NOTIMPL;
    if ((flags & (FolderCreate | FolderDontVerify)) == FolderDontVerify) return S_OK;
    DWORD attributes = BridgeGetFileAttributesW(path);
    if (attributes == INVALID_FILE_ATTRIBUTES && (flags & FolderCreate))
    {
        if (BridgeCreateDirectoryW(path, nullptr)) return S_OK;
        const auto error = BridgeGetLastError();
        if (error != ERROR_ALREADY_EXISTS) return HRESULT_FROM_WIN32(error);
        // Another caller may have created it since the first lookup.
        attributes = BridgeGetFileAttributesW(path);
    }
    if (attributes == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(BridgeGetLastError());
    return attributes & FILE_ATTRIBUTE_DIRECTORY ? S_OK : HRESULT_FROM_WIN32(ERROR_DIRECTORY);
}

bool SupportedFolderToken(HANDLE token)
{
    return !token || token == INVALID_HANDLE_VALUE;
}

bool ShellPathToAnsi(LPCWSTR path, LPSTR output)
{
    if (!output) return false;
    output[0] = '\0';
    return WideCharToMultiByte(Win32Bridge::Bridge::BridgeGetACP(), 0,
        path, -1, output, MAX_PATH, nullptr, nullptr) != 0;
}

bool ShellPathToWide(LPCSTR path, wchar_t (&output)[MAX_PATH])
{
    return !path || MultiByteToWideChar(Win32Bridge::Bridge::BridgeGetACP(), 0,
        path, -1, output, MAX_PATH) != 0;
}

HRESULT WINAPI BridgeSHGetFolderPathAndSubDirW(
    HWND, int folder, HANDLE token, DWORD type, LPCWSTR subdir, LPWSTR path)
{
    if (!path) return E_INVALIDARG;
    path[0] = L'\0';
    if (type > 1) return E_INVALIDARG;
    if (!SupportedFolderToken(token)) return E_NOTIMPL;
    const auto* base = DefaultFolderPath(folder & 0xff);
    if (!base) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    wchar_t full[MAX_PATH]{};
    LPCWSTR value = base;
    if (subdir && *subdir)
    {
        if (*subdir == L'\\' || *subdir == L'/' || wcschr(subdir, L':')) return E_INVALIDARG;
        try
        {
            const auto combined = JoinGuestPath(base, subdir);
            const DWORD length = Win32Bridge::Bridge::BridgeGetFullPathNameW(combined.c_str(), MAX_PATH, full, nullptr);
            if (!length) return HRESULT_FROM_WIN32(Win32Bridge::Bridge::BridgeGetLastError());
            if (length >= MAX_PATH) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
            const auto prefixLength = wcslen(base);
            if (_wcsnicmp(full, base, prefixLength) != 0 ||
                (full[prefixLength] && full[prefixLength] != L'\\')) return E_INVALIDARG;
            value = full;
        }
        catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    }
    const HRESULT status = VerifyGuestFolder(value, static_cast<DWORD>(folder) & 0xffffu);
    if (FAILED(status)) return status;
    wcscpy_s(path, MAX_PATH, value);
    return S_OK;
}

HRESULT WINAPI BridgeSHGetFolderPathAndSubDirA(
    HWND owner, int folder, HANDLE token, DWORD type, LPCSTR subdir, LPSTR path)
{
    if (!path) return E_INVALIDARG;
    path[0] = '\0';
    wchar_t subdirWide[MAX_PATH]{}, wide[MAX_PATH]{};
    if (!ShellPathToWide(subdir, subdirWide)) return HRESULT_FROM_WIN32(GetLastError());
    const HRESULT status = BridgeSHGetFolderPathAndSubDirW(owner, folder, token, type, subdirWide, wide);
    if (FAILED(status)) return status;
    return ShellPathToAnsi(wide, path) ? S_OK : HRESULT_FROM_WIN32(GetLastError());
}

HRESULT WINAPI BridgeSHGetFolderPathA(HWND owner, int folder, HANDLE token, DWORD type, LPSTR path)
{
    return BridgeSHGetFolderPathAndSubDirA(owner, folder, token, type, nullptr, path);
}
}

HRESULT WINAPI Win32Bridge::Bridge::BridgeSHGetFolderPathW(HWND owner, int folder, HANDLE token, DWORD type, LPWSTR path)
{
    return BridgeSHGetFolderPathAndSubDirW(owner, folder, token, type, nullptr, path);
}

namespace
{
struct KnownGuestFolder
{
    GUID id;
    int csidl;
    LPCWSTR path;
};

const KnownGuestFolder* FindKnownGuestFolder(REFGUID id)
{
    // NT 6.1 folder IDs with a backing directory or namespace node in the guest.
    static constexpr KnownGuestFolder folders[] = {
        {{0xb4bfcc3a, 0xdb2c, 0x424c, {0xb0, 0x29, 0x7f, 0xe9, 0x9a, 0x87, 0xc6, 0x41}}, 16, nullptr}, // Desktop
        {{0xfdd39ad0, 0x238f, 0x46af, {0xad, 0xb4, 0x6c, 0x85, 0x48, 0x03, 0x69, 0xc7}}, 5, nullptr}, // Documents
        {{0x374de290, 0x123f, 0x4565, {0x91, 0x64, 0x39, 0xc4, 0x92, 0x5e, 0x46, 0x7b}}, -1, L"C:\\Users\\Default\\Downloads"}, // Downloads
        {{0xa77f5d77, 0x2e2b, 0x44c3, {0xa6, 0xa2, 0xab, 0xa6, 0x01, 0x05, 0x4a, 0x51}}, 2, nullptr}, // Programs
        {{0x0139d44e, 0x6afe, 0x49f2, {0x86, 0x90, 0x3d, 0xaf, 0xca, 0xe6, 0xff, 0xb8}}, 23, nullptr}, // CommonPrograms
        {{0x82a5ea35, 0xd9cd, 0x47c5, {0x96, 0x29, 0xe1, 0x5d, 0x2f, 0x71, 0x4e, 0x6e}}, 24, nullptr}, // CommonStartup
        {{0x625b53c3, 0xab48, 0x4ec1, {0xba, 0x1f, 0xa1, 0xef, 0x41, 0x46, 0xfc, 0x19}}, 11, nullptr}, // StartMenu
        {{0xa4115719, 0xd62e, 0x491d, {0xaa, 0x7c, 0xe7, 0x4b, 0x8b, 0xe3, 0xb0, 0x67}}, 22, nullptr}, // CommonStartMenu
        {{0x3eb685db, 0x65f9, 0x4cf6, {0xa0, 0x3a, 0xe3, 0xef, 0x65, 0x72, 0x9f, 0x3d}}, 26, nullptr}, // RoamingAppData
        {{0xf1b32785, 0x6fba, 0x4fcf, {0x9d, 0x55, 0x7b, 0x8e, 0x7f, 0x15, 0x70, 0x91}}, 28, nullptr}, // LocalAppData
        {{0xa520a1a4, 0x1780, 0x4ff6, {0xbd, 0x18, 0x16, 0x73, 0x43, 0xc5, 0xaf, 0x16}}, -1, L"C:\\Users\\Default\\AppData\\LocalLow"}, // LocalAppDataLow
        {{0x62ab5d82, 0xfdc1, 0x4dc3, {0xa9, 0xdd, 0x07, 0x0d, 0x1d, 0x49, 0x5d, 0x97}}, 35, nullptr}, // ProgramData
        {{0x905e63b6, 0xc1bf, 0x494e, {0xb2, 0x9c, 0x65, 0xb7, 0x32, 0xd3, 0xd2, 0x1a}}, 38, nullptr}, // ProgramFiles
        {{0x6d809377, 0x6af0, 0x444b, {0x89, 0x57, 0xa3, 0x77, 0x3f, 0x02, 0x20, 0x0e}}, 38, nullptr}, // ProgramFilesX64
        {{0x7c5a40ef, 0xa0fb, 0x4bfc, {0x87, 0x4a, 0xc0, 0xf2, 0xe0, 0xb9, 0xfa, 0x8e}}, 42, nullptr}, // ProgramFilesX86
        {{0xf7f1ed05, 0x9f6d, 0x47a2, {0xaa, 0xae, 0x29, 0xd3, 0x17, 0xc6, 0xf0, 0x66}}, 43, nullptr}, // ProgramFilesCommon
        {{0x6365d5a7, 0x0f0d, 0x45e5, {0x87, 0xf6, 0x0d, 0xa5, 0x6b, 0x6a, 0x4f, 0x7d}}, 43, nullptr}, // ProgramFilesCommonX64
        {{0xde974d24, 0xd9c6, 0x4d3e, {0xbf, 0x91, 0xf4, 0x45, 0x51, 0x20, 0xb9, 0x17}}, 44, nullptr}, // ProgramFilesCommonX86
        {{0x5e6c858f, 0x0e22, 0x4760, {0x9a, 0xfe, 0xea, 0x33, 0x17, 0xb6, 0x71, 0x73}}, 40, nullptr}, // Profile
        {{0xf38bf404, 0x1d43, 0x42f2, {0x93, 0x05, 0x67, 0xde, 0x0b, 0x28, 0xfc, 0x23}}, 36, nullptr}, // Windows
        {{0x1ac14e77, 0x02e7, 0x4e5d, {0xb7, 0x44, 0x2e, 0xb1, 0xae, 0x51, 0x98, 0xb7}}, 37, nullptr}, // System
        {{0xd65231b0, 0xb2f1, 0x4857, {0xa4, 0xce, 0xa8, 0xe7, 0xc6, 0xea, 0x7d, 0x27}}, 41, nullptr}, // SystemX86
        {{0x33e28130, 0x4e1e, 0x4676, {0x83, 0x5a, 0x98, 0x39, 0x5c, 0x3b, 0xc3, 0xbb}}, 39, nullptr}, // Pictures
        {{0x4bd8d571, 0x6d19, 0x48d3, {0xbe, 0x97, 0x42, 0x22, 0x20, 0x08, 0x0e, 0x43}}, 13, nullptr}, // Music
        {{0x18989b1d, 0x99b5, 0x455b, {0x84, 0x1c, 0xab, 0x7c, 0x74, 0xe4, 0xdd, 0xfc}}, 14, nullptr}, // Videos
        {{0xdfdf76a2, 0xc82a, 0x4d63, {0x90, 0x6a, 0x56, 0x44, 0xac, 0x45, 0x73, 0x85}}, -1, L"C:\\Users\\Public"}, // Public
        {{0x0ac0837c, 0xbbf8, 0x452a, {0x85, 0x0d, 0x79, 0xd0, 0x8e, 0x66, 0x7c, 0xa7}}, 17, nullptr}, // ComputerFolder
        {{0xb97d20bb, 0xf46a, 0x4c97, {0xba, 0x10, 0x5e, 0x36, 0x08, 0x43, 0x08, 0x54}}, 7, nullptr}, // Startup
        {{0xfd228cb7, 0xae11, 0x4ae3, {0x86, 0x4c, 0x16, 0xf3, 0x91, 0x0a, 0xb8, 0xfe}}, 20, nullptr}, // Fonts
        {{0x1777f761, 0x68ad, 0x4d8a, {0x87, 0xbd, 0x30, 0xb7, 0x59, 0xfa, 0x33, 0xdd}}, 6, nullptr}, // Favorites
        {{0xae50c081, 0xebd2, 0x438a, {0x86, 0x55, 0x8a, 0x09, 0x2e, 0x34, 0x98, 0x7a}}, 8, nullptr}, // Recent
        {{0x8983036c, 0x27c0, 0x404b, {0x8f, 0x08, 0x10, 0x2d, 0x10, 0xdc, 0xfd, 0x74}}, 9, nullptr}, // SendTo
        {{0xa63293e8, 0x664e, 0x48db, {0xa0, 0x79, 0xdf, 0x75, 0x9e, 0x05, 0x09, 0xf7}}, 21, nullptr}, // Templates
        {{0xb94237e7, 0x57ac, 0x4347, {0x91, 0x51, 0xb0, 0x8c, 0x6c, 0x32, 0xd1, 0xf7}}, 45, nullptr}, // CommonTemplates
        {{0xc4aa340d, 0xf20f, 0x4863, {0xaf, 0xef, 0xf8, 0x7e, 0xf2, 0xe6, 0xba, 0x25}}, 25, nullptr}, // PublicDesktop
        {{0xed4824af, 0xdce4, 0x45a8, {0x81, 0xe2, 0xfc, 0x79, 0x65, 0x08, 0x36, 0x34}}, 46, nullptr}, // PublicDocuments
        {{0x3214fab5, 0x9757, 0x4298, {0xbb, 0x61, 0x92, 0xa9, 0xde, 0xaa, 0x44, 0xff}}, 53, nullptr}, // PublicMusic
        {{0xb6ebfb86, 0x6907, 0x413c, {0x9a, 0xf7, 0x4f, 0xc2, 0xab, 0xf0, 0x7c, 0xc5}}, 54, nullptr}, // PublicPictures
        {{0x2400183a, 0x6185, 0x49fb, {0xa2, 0xd8, 0x4a, 0x39, 0x2a, 0x60, 0x2b, 0xa3}}, 55, nullptr}, // PublicVideos
        {{0x724ef170, 0xa42d, 0x4fef, {0x9f, 0x26, 0xb6, 0x0e, 0x84, 0x6f, 0xba, 0x4f}}, 48, nullptr}, // AdminTools
        {{0xd0384e7d, 0xbac3, 0x4797, {0x8f, 0x14, 0xcb, 0xa2, 0x29, 0xb3, 0x92, 0xb5}}, 47, nullptr}, // CommonAdminTools
        {{0x352481e8, 0x33be, 0x4251, {0xba, 0x85, 0x60, 0x07, 0xca, 0xed, 0xcf, 0x9d}}, 32, nullptr}, // InternetCache
        {{0xd9dc8a3b, 0xb784, 0x432e, {0xa7, 0x81, 0x5a, 0x11, 0x30, 0xa7, 0x59, 0x63}}, 34, nullptr}, // History
    };
    for (const auto& folder : folders)
        if (IsEqualGUID(id, folder.id)) return &folder;
    return nullptr;
}

HRESULT ResolveKnownGuestFolder(REFGUID id, DWORD flags, HANDLE token, LPCWSTR* path)
{
    if (!SupportedFolderToken(token)) return E_NOTIMPL;
    const auto* folder = FindKnownGuestFolder(id);
    if (!folder) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    *path = folder->path ? folder->path : DefaultFolderPath(folder->csidl);
    return *path ? VerifyGuestFolder(*path, flags) : E_FAIL;
}

HRESULT WINAPI BridgeSHGetKnownFolderPath(REFGUID id, DWORD flags, HANDLE token, PWSTR* path)
{
    if (!path) return E_INVALIDARG;
    *path = nullptr;
    LPCWSTR value = nullptr;
    const HRESULT status = ResolveKnownGuestFolder(id, flags, token, &value);
    if (FAILED(status)) return status;
    const size_t bytes = (wcslen(value) + 1) * sizeof(wchar_t);
    *path = static_cast<PWSTR>(Win32Bridge::Bridge::BridgeCoTaskMemAlloc(bytes));
    if (!*path) return E_OUTOFMEMORY;
    memcpy(*path, value, bytes);
    return S_OK;
}

HRESULT WINAPI BridgeSHGetFolderPathEx(REFGUID id, DWORD flags, HANDLE token, LPWSTR path, UINT count)
{
    if (!path || !count) return E_INVALIDARG;
    path[0] = L'\0';
    LPCWSTR value = nullptr;
    const HRESULT status = ResolveKnownGuestFolder(id, flags, token, &value);
    if (FAILED(status)) return status;
    if (wcslen(value) >= count) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    wcscpy_s(path, count, value);
    return S_OK;
}

HRESULT WINAPI BridgeSHGetKnownFolderIDList(REFGUID id, DWORD flags, HANDLE token, PVOID* item)
{
    if (!item) return E_INVALIDARG;
    *item = nullptr;
    if (!SupportedFolderToken(token) || (flags & FolderAliasOnly)) return E_NOTIMPL;
    const auto* folder = FindKnownGuestFolder(id);
    if (folder && folder->csidl == 17) // CSIDL_DRIVES
        *item = CreateVirtualPidl(VirtualShellNode::Computer, L"");
    else
    {
        LPCWSTR path = nullptr;
        const HRESULT status = ResolveKnownGuestFolder(id, flags, token, &path);
        if (FAILED(status)) return status;
        *item = CreateVirtualPidl(VirtualShellNode::Directory, path);
    }
    return *item ? S_OK : E_OUTOFMEMORY;
}

HRESULT WINAPI BridgeSHGetKnownFolderItem(REFGUID id, DWORD flags, HANDLE token, REFIID iid, void** item)
{
    if (!item) return E_POINTER;
    *item = nullptr;
    LPCWSTR path = nullptr;
    const HRESULT status = ResolveKnownGuestFolder(id, flags, token, &path);
    if (FAILED(status)) return status;
    return Win32Bridge::Bridge::BridgeSHCreateItemFromParsingName(path, nullptr, iid, item);
}

HRESULT WINAPI BridgeSHGetFolderLocation(HWND owner, int folder, HANDLE token, DWORD reserved, PVOID* item)
{
    if (!item) return E_INVALIDARG;
    *item = nullptr;
    if (reserved) return E_INVALIDARG;
    if (!SupportedFolderToken(token)) return E_NOTIMPL;
    if ((folder & 0xff) == CsidlDesktop || (folder & 0xff) == CsidlDrives)
        return Win32Bridge::Bridge::BridgeSHGetSpecialFolderLocation(owner, folder, item);
    wchar_t path[MAX_PATH]{};
    const HRESULT status = Win32Bridge::Bridge::BridgeSHGetFolderPathW(owner, folder, token, 0, path);
    if (FAILED(status)) return status;
    *item = CreateVirtualPidl(VirtualShellNode::Directory, path);
    return *item ? S_OK : E_OUTOFMEMORY;
}

BOOL WINAPI BridgeSHGetSpecialFolderPathA(HWND owner, LPSTR path, int folder, BOOL create)
{
    return SUCCEEDED(BridgeSHGetFolderPathA(owner, folder | (create ? FolderCreate : 0), nullptr, 0, path));
}

BOOL WINAPI BridgeSHGetPathFromIDListEx(const void* itemIdList, LPWSTR path, DWORD count, DWORD options)
{
    if (!path || !count) return FALSE;
    path[0] = L'\0';
    if (options) return FALSE; // The guest has no short-name aliases or network printers.
    VirtualPidlData item{};
    if (!ReadVirtualPidl(const_cast<void*>(itemIdList), &item) ||
        item.node < VirtualShellNode::Drive || !item.path[0]) return FALSE;
    if (wcslen(item.path) >= count) return FALSE;
    wcscpy_s(path, count, item.path);
    return TRUE;
}

BOOL WINAPI BridgeSHGetPathFromIDListA(const void* item, LPSTR path)
{
    if (!path) return FALSE;
    path[0] = '\0';
    wchar_t wide[MAX_PATH]{};
    return BridgeSHGetPathFromIDListEx(item, wide, MAX_PATH, 0) && ShellPathToAnsi(wide, path);
}

HRESULT WINAPI BridgeSHILCreateFromPath(LPCWSTR path, PVOID* item, DWORD* attributes)
{
    using namespace Win32Bridge::Bridge;
    if (!item) return E_INVALIDARG;
    *item = nullptr;
    if (!path || !*path) return E_INVALIDARG;
    wchar_t full[MAX_PATH]{};
    DWORD length = 0;
    try { length = BridgeGetFullPathNameW(path, MAX_PATH, full, nullptr); }
    catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    if (!length) return HRESULT_FROM_WIN32(BridgeGetLastError());
    if (length >= MAX_PATH) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
    const DWORD fileAttributes = BridgeGetFileAttributesW(full);
    if (fileAttributes == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(BridgeGetLastError());
    const bool directory = (fileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const auto node = length == 3 && full[1] == L':' && full[2] == L'\\' ? VirtualShellNode::Drive
        : directory ? VirtualShellNode::Directory : VirtualShellNode::File;
    *item = CreateVirtualPidl(node, full);
    if (!*item) return E_OUTOFMEMORY;
    if (attributes)
        *attributes &= 0x40000000u | (directory ? 0x20000000u : 0); // SFGAO_FILESYSTEM | SFGAO_FOLDER
    return S_OK;
}

PVOID WINAPI BridgeILCreateFromPathW(LPCWSTR path)
{
    PVOID item = nullptr;
    BridgeSHILCreateFromPath(path, &item, nullptr);
    return item;
}

PVOID WINAPI BridgeILCreateFromPathA(LPCSTR path)
{
    wchar_t wide[MAX_PATH]{};
    return ShellPathToWide(path, wide) ? BridgeILCreateFromPathW(wide) : nullptr;
}
}

void WINAPI Win32Bridge::Bridge::BridgeDragAcceptFiles(HWND, BOOL) { }
void WINAPI Win32Bridge::Bridge::BridgeDragFinish(HANDLE) { }
void WINAPI Win32Bridge::Bridge::BridgeSHAddToRecentDocs(UINT, LPCVOID) { }
HRESULT WINAPI Win32Bridge::Bridge::BridgeSHCreateItemFromParsingName(
    PCWSTR path, PVOID, REFIID iid, void** result)
{
    return CreateGuestShellItemFromPath(path, iid, result);
}
int WINAPI Win32Bridge::Bridge::BridgeShellAboutW(HWND owner, LPCWSTR title, LPCWSTR text, HICON icon)
{
    return ShowGuestShellAbout(owner, title, text, icon);
}
UINT WINAPI Win32Bridge::Bridge::BridgeDragQueryFileW(HANDLE, UINT file, LPWSTR, UINT)
{
    return file == 0xffffffffu ? 0 : 0;
}
BOOL WINAPI BridgeDragQueryPoint(HANDLE, LPPOINT point)
{
    if (point) *point = POINT{};
    return FALSE;
}
HRESULT WINAPI BridgeSHParseDisplayName(
    LPCWSTR name, PVOID, PVOID* itemIdList, DWORD attributes, DWORD* resolvedAttributes)
{
    if (!itemIdList) return E_POINTER;
    *itemIdList = nullptr;
    if (!name || !*name) return E_INVALIDARG;
    const VirtualShellNode node = NodeForGuestPath(name);
    *itemIdList = CreateVirtualPidl(node, name);
    if (!*itemIdList) return E_OUTOFMEMORY;
    if (resolvedAttributes)
    {
        DWORD value = 0;
        if (node == VirtualShellNode::Directory || node == VirtualShellNode::Drive)
            value |= attributes & 0x20000000u; // SFGAO_FOLDER
        value |= attributes & 0x40000000u; // SFGAO_FILESYSTEM
        *resolvedAttributes = value;
    }
    return S_OK;
}
HRESULT WINAPI BridgeSHOpenFolderAndSelectItems(PVOID folder, UINT count, PVOID*, DWORD)
{
    VirtualPidlData data{};
    return ReadVirtualPidl(folder, &data) && count <= 0xffffu ? S_OK : E_INVALIDARG;
}
BOOL WINAPI BridgeShellNotifyIconW(DWORD message, PVOID data)
{
    // The bridge has no system notification area.  Accept well-formed add,
    // modify and delete requests as a virtual tray so applications do not
    // abort merely because the host shell is intentionally absent.
    if (!data || message > 4u) return FALSE;
    return TRUE;
}
int WINAPI BridgeSHCreateDirectory(HWND, LPCWSTR path)
{
    if (!path || !*path) return ERROR_INVALID_PARAMETER;
    if (Win32Bridge::Bridge::BridgeCreateDirectoryW(path, nullptr)) return ERROR_SUCCESS;
    const DWORD error = Win32Bridge::Bridge::BridgeGetLastError();
    return error == ERROR_ALREADY_EXISTS ? ERROR_SUCCESS : static_cast<int>(error);
}

// Shell parsing differs from CRT argv parsing for argv[0] and runs of
// quotes. Reference: ReactOS dll/win32/shell32/wine/shell32_main.c.
static LPWSTR* WINAPI BridgeCommandLineToArgvW(LPCWSTR command, int* count)
{
    using namespace Win32Bridge::Bridge;
    if (!command || !count) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    *count = 0;
    try
    {
        std::vector<std::wstring> args(1);
        auto blank = [](wchar_t c) { return c == L' ' || c == L'\t'; };
        std::vector<wchar_t> path;
        if (!*command)
        {
            // Windows feeds the unquoted executable path through the same
            // parser. Always use the guest image, never the shell host path.
            path.resize(32768);
            const DWORD n = BridgeGetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
            if (!n || n >= path.size()) return nullptr;
            command = path.data();
        }
        const wchar_t* p = command;
        if (*p == L'"')
        {
            const wchar_t* start = ++p;
            while (*p && *p != L'"') ++p;
            args[0].assign(start, p);
            if (*p) ++p;
        }
        else
        {
            while (*p && !blank(*p)) ++p;
            args[0].assign(command, p);
        }
        while (*p)
        {
            while (blank(*p)) ++p;
            if (!*p) break;
            args.emplace_back();
            auto& arg = args.back();
            bool quoted = false;
            while (*p && (quoted || !blank(*p)))
            {
                const wchar_t* start = p;
                while (*p == L'\\') ++p;
                const size_t slashes = p - start;
                if (*p != L'"')
                {
                    arg.append(slashes, L'\\');
                    if (*p && (quoted || !blank(*p))) arg.push_back(*p++);
                    continue;
                }
                arg.append(slashes / 2, L'\\');
                if (slashes & 1) { arg.push_back(L'"'); ++p; }
                size_t quotes = quoted ? 1 : 0;
                while (*p == L'"') { ++quotes; ++p; }
                arg.append(quotes / 3, L'"');
                quoted = quotes % 3 == 1;
            }
        }
        if (args.size() > INT_MAX) { BridgeSetLastError(ERROR_ARITHMETIC_OVERFLOW); return nullptr; }
        size_t bytes = (args.size() + 1) * sizeof(LPWSTR);
        for (const auto& arg : args) bytes += (arg.size() + 1) * sizeof(wchar_t);
        auto argv = static_cast<LPWSTR*>(BridgeLocalAlloc(LMEM_FIXED, bytes));
        if (!argv) return nullptr;
        auto dest = reinterpret_cast<LPWSTR>(argv + args.size() + 1);
        for (size_t i = 0; i < args.size(); ++i)
        {
            argv[i] = dest;
            const size_t length = args[i].size() + 1;
            memcpy(dest, args[i].c_str(), length * sizeof(wchar_t));
            dest += length;
        }
        argv[args.size()] = nullptr;
        *count = static_cast<int>(args.size());
        return argv;
    }
    catch (const std::bad_alloc&) { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
}

Win32Bridge::Bridge::ImportResolution Win32Bridge::Bridge::ResolveShell32Import(const ImportedSymbol& symbol)
{
    auto resolution = CompatibilityCatalog::Resolve(symbol);
    if (_wcsicmp(symbol.library.c_str(), L"shfolder.dll") == 0)
    {
        if (_wcsicmp(symbol.name.c_str(), L"shgetfolderpatha") == 0 || (symbol.importedByOrdinal && symbol.ordinal == 1))
            resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetFolderPathA);
        else if (_wcsicmp(symbol.name.c_str(), L"shgetfolderpathw") == 0 || (symbol.importedByOrdinal && symbol.ordinal == 2))
            resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetFolderPathW);
        if (resolution.targetAddress) resolution.disposition = ImportDisposition::NeedsBridge;
        return resolution;
    }
    if (_wcsicmp(symbol.library.c_str(), L"shell32.dll") != 0) return resolution;
    if (symbol.importedByOrdinal)
    {
        if (symbol.ordinal == 165)
        {
            resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHCreateDirectory);
            resolution.disposition = ImportDisposition::NeedsBridge;
        }
        return resolution;
    }
    if (_wcsicmp(symbol.name.c_str(), L"commandlinetoargvw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCommandLineToArgvW);
    else if (_wcsicmp(symbol.name.c_str(), L"shbrowseforfolderw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHBrowseForFolderW);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetfileinfow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetFileInfoW);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetpathfromidlistw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetPathFromIDListW);
    else if (_wcsicmp(symbol.name.c_str(), L"extracticonexw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeExtractIconExW);
    else if (_wcsicmp(symbol.name.c_str(), L"extracticonexa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeExtractIconExA);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetdesktopfolder") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetDesktopFolder);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetspecialfolderlocation") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetSpecialFolderLocation);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetspecialfolderpathw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetSpecialFolderPathW);
    else if (_wcsicmp(symbol.name.c_str(), L"shfileoperationw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHFileOperationW);
    else if (_wcsicmp(symbol.name.c_str(), L"shchangenotify") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHChangeNotify);
    else if (_wcsicmp(symbol.name.c_str(), L"shellexecuteexw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeShellExecuteExW);
    else if (_wcsicmp(symbol.name.c_str(), L"shellexecutew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeShellExecuteW);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetfolderpathw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetFolderPathW);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetfolderpatha") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetFolderPathA);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetfolderpathandsubdirw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetFolderPathAndSubDirW);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetfolderpathandsubdira") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetFolderPathAndSubDirA);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetfolderpathex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetFolderPathEx);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetknownfolderpath") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetKnownFolderPath);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetknownfolderidlist") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetKnownFolderIDList);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetknownfolderitem") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetKnownFolderItem);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetfolderlocation") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetFolderLocation);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetspecialfolderpatha") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetSpecialFolderPathA);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetpathfromidlist") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetPathFromIDListA);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetpathfromidlista") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetPathFromIDListA);
    else if (_wcsicmp(symbol.name.c_str(), L"shgetpathfromidlistex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHGetPathFromIDListEx);
    else if (_wcsicmp(symbol.name.c_str(), L"shilcreatefrompath") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHILCreateFromPath);
    else if (_wcsicmp(symbol.name.c_str(), L"ilcreatefrompathw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeILCreateFromPathW);
    else if (_wcsicmp(symbol.name.c_str(), L"ilcreatefrompatha") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeILCreateFromPathA);
    else if (_wcsicmp(symbol.name.c_str(), L"ilfree") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoTaskMemFree);
    else if (_wcsicmp(symbol.name.c_str(), L"dragacceptfiles") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDragAcceptFiles);
    else if (_wcsicmp(symbol.name.c_str(), L"dragfinish") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDragFinish);
    else if (_wcsicmp(symbol.name.c_str(), L"shaddtorecentdocs") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHAddToRecentDocs);
    else if (_wcsicmp(symbol.name.c_str(), L"shcreateitemfromparsingname") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHCreateItemFromParsingName);
    else if (_wcsicmp(symbol.name.c_str(), L"shellaboutw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeShellAboutW);
    else if (_wcsicmp(symbol.name.c_str(), L"dragqueryfilew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDragQueryFileW);
    else if (_wcsicmp(symbol.name.c_str(), L"dragquerypoint") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDragQueryPoint);
    else if (_wcsicmp(symbol.name.c_str(), L"shparsedisplayname") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHParseDisplayName);
    else if (_wcsicmp(symbol.name.c_str(), L"shopenfolderandselectitems") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHOpenFolderAndSelectItems);
    else if (_wcsicmp(symbol.name.c_str(), L"shell_notifyiconw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeShellNotifyIconW);
    if (resolution.targetAddress)
    {
        resolution.disposition = ImportDisposition::NeedsBridge;
        resolution.note = L"Shell adapter: virtual files and UWP pickers; desktop PIDLs are not exposed to the guest.";
    }
    return resolution;
}
