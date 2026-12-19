#include "pch.h"
#include "Bridge/OleShims.h"
#include "Bridge/ShellLinkReader.h"
#include "Bridge/Comdlg32Shims.h"
#include "Bridge/GDI/Gdi32Shims.h"
#include "Bridge/Kernel32Shims.h"
#include "Bridge/RuntimeDiagnostics.h"
#include "Bridge/User32Shims.h"
#include "Bridge/Win32Shims.h"
#include "Bridge/Advapi32Shims.h"
#include "Bridge/GuestModule.h"
#include "Bridge/GuestWindow.h"
#include "Bridge/ComIdentifiers.h"
#include "Bridge/AutomationData.h"
#include "Bridge/WindowsCodecs.h"
#include "Bridge/FileStreams.h"
#include <bcrypt.h>
#include <coml2api.h>
#include <ctxtcall.h>
#include <propidl.h>
#include <propsys.h>
#include <propvarutil.h>
#include <roapi.h>
#include <objidl.h>
#include <oaidl.h>

// Guest Automation vtables omitted by the AppContainer SDK partition.
#ifndef __IErrorInfo_INTERFACE_DEFINED__
MIDL_INTERFACE("1CF2B120-547D-101B-8E65-08002B2BD119") IErrorInfo : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE GetGUID(GUID*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetSource(BSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDescription(BSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetHelpFile(BSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetHelpContext(DWORD*) = 0;
};
#endif
#ifndef __ICreateErrorInfo_INTERFACE_DEFINED__
MIDL_INTERFACE("22F03340-547D-101B-8E65-08002B2BD119") ICreateErrorInfo : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE SetGUID(REFGUID) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetSource(LPOLESTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDescription(LPOLESTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetHelpFile(LPOLESTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetHelpContext(DWORD) = 0;
};
#endif
#ifndef __ISupportErrorInfo_INTERFACE_DEFINED__
MIDL_INTERFACE("DF0B3D60-548F-101B-8E65-08002B2BD119") ISupportErrorInfo : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE InterfaceSupportsErrorInfo(REFIID) = 0;
};
#endif
#ifndef __ITypeInfo_INTERFACE_DEFINED__
MIDL_INTERFACE("00020401-0000-0000-C000-000000000046") ITypeInfo : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE GetTypeAttr(TYPEATTR**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetTypeComp(ITypeComp**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetFuncDesc(UINT, FUNCDESC**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetVarDesc(UINT, VARDESC**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetNames(MEMBERID, BSTR*, UINT, UINT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetRefTypeOfImplType(UINT, HREFTYPE*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetImplTypeFlags(UINT, INT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetIDsOfNames(LPOLESTR*, UINT, MEMBERID*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Invoke(PVOID, MEMBERID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDocumentation(MEMBERID, BSTR*, BSTR*, DWORD*, BSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDllEntry(MEMBERID, INVOKEKIND, BSTR*, BSTR*, WORD*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetRefTypeInfo(HREFTYPE, ITypeInfo**) = 0;
    virtual HRESULT STDMETHODCALLTYPE AddressOfMember(MEMBERID, INVOKEKIND, PVOID*) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown*, REFIID, PVOID*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetMops(MEMBERID, BSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetContainingTypeLib(ITypeLib**, UINT*) = 0;
    virtual void STDMETHODCALLTYPE ReleaseTypeAttr(TYPEATTR*) = 0;
    virtual void STDMETHODCALLTYPE ReleaseFuncDesc(FUNCDESC*) = 0;
    virtual void STDMETHODCALLTYPE ReleaseVarDesc(VARDESC*) = 0;
};
#endif
#include <cstring>

#include <chrono>
#include <mutex>
#include <memory>
#include <atomic>
#include <new>
#include <string>
#include <thread>
#include <vector>
#include <unordered_map>
#include <utility>
#include <list>
#include <algorithm>
#include <array>
#include <cwctype>
#include <limits>
#include <string_view>

using namespace Win32Bridge::Bridge;
namespace
{
    thread_local unsigned g_comCount = 0;
    thread_local DWORD g_comApartment = 0xffffffffu;
    thread_local IErrorInfo* g_comErrorInfo = nullptr;
    std::mutex g_dropTargetsLock;
    std::unordered_map<ULONG_PTR, IUnknown*> g_dropTargets;
    constexpr GUID GuestClsidShellLink =
        { 0x00021401, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };
    constexpr GUID GuestIidShellLinkW =
        { 0x000214f9, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };
    constexpr GUID GuestIidPersist =
        { 0x0000010c, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };
    constexpr GUID GuestIidPersistFile =
        { 0x0000010b, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };
    constexpr GUID GuestIidUnknown =
        { 0x00000000, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };

    bool GuestComAddRef(IUnknown* value);
    void GuestComRelease(IUnknown* value);
    HRESULT EnterGuestComApartment(DWORD apartment);
    HRESULT QueryGuestComInterface(IUnknown* object, REFIID iid, void** result);

    struct GuestIDropSource : IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escapePressed,
            DWORD keyState) = 0;
        virtual HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD effect) = 0;
    };

    struct GuestIDropTarget : IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* dataObject,
            DWORD keyState, POINTL point, DWORD* effect) = 0;
        virtual HRESULT STDMETHODCALLTYPE DragOver(DWORD keyState, POINTL point,
            DWORD* effect) = 0;
        virtual HRESULT STDMETHODCALLTYPE DragLeave() = 0;
        virtual HRESULT STDMETHODCALLTYPE Drop(IDataObject* dataObject,
            DWORD keyState, POINTL point, DWORD* effect) = 0;
    };

    HRESULT SafeQueryContinueDrag(GuestIDropSource* source, BOOL escapePressed,
        DWORD keyState)
    {
        __try { return source->QueryContinueDrag(escapePressed, keyState); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return E_UNEXPECTED; }
    }

    HRESULT SafeGiveFeedback(GuestIDropSource* source, DWORD effect)
    {
        __try { return source->GiveFeedback(effect); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return E_UNEXPECTED; }
    }

    HRESULT SafeDragEnter(GuestIDropTarget* target, IDataObject* dataObject,
        DWORD keyState, POINTL point, DWORD* effect)
    {
        __try { return target->DragEnter(dataObject, keyState, point, effect); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return E_UNEXPECTED; }
    }

    HRESULT SafeDragOver(GuestIDropTarget* target, DWORD keyState, POINTL point,
        DWORD* effect)
    {
        __try { return target->DragOver(keyState, point, effect); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return E_UNEXPECTED; }
    }

    HRESULT SafeDragLeave(GuestIDropTarget* target)
    {
        __try { return target->DragLeave(); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return E_UNEXPECTED; }
    }

    HRESULT SafeDrop(GuestIDropTarget* target, IDataObject* dataObject,
        DWORD keyState, POINTL point, DWORD* effect)
    {
        __try { return target->Drop(dataObject, keyState, point, effect); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return E_UNEXPECTED; }
    }

    DWORD DragKeyState()
    {
        constexpr DWORD MouseKeyLeft = 0x0001u;
        constexpr DWORD MouseKeyRight = 0x0002u;
        constexpr DWORD MouseKeyShift = 0x0004u;
        constexpr DWORD MouseKeyControl = 0x0008u;
        constexpr DWORD MouseKeyMiddle = 0x0010u;
        DWORD state = 0;
        if (BridgeGetKeyState(VK_LBUTTON) < 0) state |= MouseKeyLeft;
        if (BridgeGetKeyState(VK_RBUTTON) < 0) state |= MouseKeyRight;
        if (BridgeGetKeyState(VK_MBUTTON) < 0) state |= MouseKeyMiddle;
        if (BridgeGetKeyState(VK_SHIFT) < 0) state |= MouseKeyShift;
        if (BridgeGetKeyState(VK_CONTROL) < 0) state |= MouseKeyControl;
        return state;
    }

    GuestIDropTarget* RegisteredDropTargetAt(POINT point, HWND* targetWindow)
    {
        if (targetWindow) *targetWindow = nullptr;
        HWND window = BridgeWindowFromPoint(point);
        while (window)
        {
            IUnknown* registered = nullptr;
            {
                std::lock_guard<std::mutex> guard(g_dropTargetsLock);
                const auto found = g_dropTargets.find(
                    reinterpret_cast<ULONG_PTR>(window));
                if (found != g_dropTargets.end() && GuestComAddRef(found->second))
                    registered = found->second;
            }
            if (registered)
            {
                if (targetWindow) *targetWindow = window;
                return reinterpret_cast<GuestIDropTarget*>(registered);
            }
            window = BridgeGetParent(window);
        }
        return nullptr;
    }

    // The desktop shell headers are not available under the UWP header
    // partition used by this project. These interfaces deliberately reproduce
    // only the documented COM ABI; guest code sees the same vtable layout and
    // never receives a host shell object.
    struct GuestIShellLinkW : IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE GetPath(LPWSTR, int, WIN32_FIND_DATAW*, DWORD) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetIDList(void**) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetIDList(const void*) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetDescription(LPWSTR, int) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetDescription(LPCWSTR) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetWorkingDirectory(LPWSTR, int) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetWorkingDirectory(LPCWSTR) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetArguments(LPWSTR, int) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetArguments(LPCWSTR) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetHotkey(WORD*) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetHotkey(WORD) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetShowCmd(int*) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetShowCmd(int) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetIconLocation(LPWSTR, int, int*) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetIconLocation(LPCWSTR, int) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetRelativePath(LPCWSTR, DWORD) = 0;
        virtual HRESULT STDMETHODCALLTYPE Resolve(HWND, DWORD) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetPath(LPCWSTR) = 0;
    };

    struct GuestIPersistFile : IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE GetClassID(CLSID*) = 0;
        virtual HRESULT STDMETHODCALLTYPE IsDirty() = 0;
        virtual HRESULT STDMETHODCALLTYPE Load(LPCOLESTR, DWORD) = 0;
        virtual HRESULT STDMETHODCALLTYPE Save(LPCOLESTR, BOOL) = 0;
        virtual HRESULT STDMETHODCALLTYPE SaveCompleted(LPCOLESTR) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetCurFile(LPOLESTR*) = 0;
    };

    template<typename T>
    void AppendValue(std::vector<BYTE>* bytes, const T& value)
    {
        const BYTE* first = reinterpret_cast<const BYTE*>(&value);
        bytes->insert(bytes->end(), first, first + sizeof(value));
    }

    void AppendBytes(std::vector<BYTE>* bytes, const void* value, size_t size)
    {
        const BYTE* first = static_cast<const BYTE*>(value);
        bytes->insert(bytes->end(), first, first + size);
    }

    HRESULT CopyShellLinkString(const std::wstring& value, LPWSTR buffer, int count)
    {
        if (!buffer || count <= 0) return E_INVALIDARG;
        const size_t capacity = static_cast<size_t>(count);
        const size_t copied = (std::min)(value.size(), capacity - 1);
        if (copied) memcpy(buffer, value.data(), copied * sizeof(wchar_t));
        buffer[copied] = L'\0';
        return copied == value.size() ? S_OK : HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }

#pragma pack(push, 1)
    struct ShellLinkHeader final
    {
        DWORD size = 0x4c;
        GUID clsid = GuestClsidShellLink;
        DWORD flags = 0;
        DWORD attributes = FILE_ATTRIBUTE_NORMAL;
        FILETIME creation{};
        FILETIME access{};
        FILETIME write{};
        DWORD fileSize = 0;
        LONG iconIndex = 0;
        DWORD showCommand = SW_SHOWNORMAL;
        WORD hotKey = 0;
        WORD reserved1 = 0;
        DWORD reserved2 = 0;
        DWORD reserved3 = 0;
    };

    struct ShellLinkInfoHeader final
    {
        DWORD size = 0;
        DWORD headerSize = 0x24;
        DWORD flags = 1;
        DWORD volumeIdOffset = 0;
        DWORD localBasePathOffset = 0;
        DWORD commonNetworkRelativeLinkOffset = 0;
        DWORD commonPathSuffixOffset = 0;
        DWORD localBasePathOffsetUnicode = 0;
        DWORD commonPathSuffixOffsetUnicode = 0;
    };

    struct ShellLinkVolumeHeader final
    {
        DWORD size = 0;
        DWORD driveType = DRIVE_FIXED;
        DWORD serialNumber = 0x57333242;
        DWORD labelOffset = 0x10;
    };
#pragma pack(pop)

    static_assert(sizeof(ShellLinkHeader) == 0x4c, "Shell Link header ABI mismatch");
    static_assert(sizeof(ShellLinkInfoHeader) == 0x24, "Shell LinkInfo header ABI mismatch");

    class GuestShellLink final : public GuestIShellLinkW, public GuestIPersistFile
    {
    public:
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
        {
            if (!result) return E_POINTER;
            *result = nullptr;
            if (IsEqualGUID(iid, GuestIidUnknown) || IsEqualGUID(iid, GuestIidShellLinkW))
                *result = static_cast<GuestIShellLinkW*>(this);
            else if (IsEqualGUID(iid, GuestIidPersist) || IsEqualGUID(iid, GuestIidPersistFile))
                *result = static_cast<GuestIPersistFile*>(this);
            else
                return E_NOINTERFACE;
            AddRef();
            return S_OK;
        }

        ULONG STDMETHODCALLTYPE AddRef() override { return ++m_references; }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG references = --m_references;
            if (!references) delete this;
            return references;
        }

        HRESULT STDMETHODCALLTYPE GetPath(LPWSTR path, int count,
            WIN32_FIND_DATAW* data, DWORD) override
        {
            if (data)
            {
                ZeroMemory(data, sizeof(*data));
                const DWORD attributes = m_target.empty()
                    ? INVALID_FILE_ATTRIBUTES : BridgeGetFileAttributesW(m_target.c_str());
                data->dwFileAttributes = attributes == INVALID_FILE_ATTRIBUTES
                    ? FILE_ATTRIBUTE_NORMAL : attributes;
            }
            return CopyShellLinkString(m_target, path, count);
        }
        HRESULT STDMETHODCALLTYPE GetIDList(void** value) override
        { if (value) *value = nullptr; return value ? E_NOTIMPL : E_POINTER; }
        HRESULT STDMETHODCALLTYPE SetIDList(const void*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetDescription(LPWSTR value, int count) override
        { return CopyShellLinkString(m_description, value, count); }
        HRESULT STDMETHODCALLTYPE SetDescription(LPCWSTR value) override
        { m_description = value ? value : L""; m_dirty = true; return S_OK; }
        HRESULT STDMETHODCALLTYPE GetWorkingDirectory(LPWSTR value, int count) override
        { return CopyShellLinkString(m_workingDirectory, value, count); }
        HRESULT STDMETHODCALLTYPE SetWorkingDirectory(LPCWSTR value) override
        { m_workingDirectory = value ? value : L""; m_dirty = true; return S_OK; }
        HRESULT STDMETHODCALLTYPE GetArguments(LPWSTR value, int count) override
        { return CopyShellLinkString(m_arguments, value, count); }
        HRESULT STDMETHODCALLTYPE SetArguments(LPCWSTR value) override
        { m_arguments = value ? value : L""; m_dirty = true; return S_OK; }
        HRESULT STDMETHODCALLTYPE GetHotkey(WORD* value) override
        { if (!value) return E_POINTER; *value = m_hotKey; return S_OK; }
        HRESULT STDMETHODCALLTYPE SetHotkey(WORD value) override
        { m_hotKey = value; m_dirty = true; return S_OK; }
        HRESULT STDMETHODCALLTYPE GetShowCmd(int* value) override
        { if (!value) return E_POINTER; *value = m_showCommand; return S_OK; }
        HRESULT STDMETHODCALLTYPE SetShowCmd(int value) override
        { m_showCommand = value; m_dirty = true; return S_OK; }
        HRESULT STDMETHODCALLTYPE GetIconLocation(LPWSTR value, int count, int* index) override
        {
            if (!index) return E_POINTER;
            *index = m_iconIndex;
            return CopyShellLinkString(m_iconPath, value, count);
        }
        HRESULT STDMETHODCALLTYPE SetIconLocation(LPCWSTR value, int index) override
        { m_iconPath = value ? value : L""; m_iconIndex = index; m_dirty = true; return S_OK; }
        HRESULT STDMETHODCALLTYPE SetRelativePath(LPCWSTR value, DWORD) override
        { m_relativePath = value ? value : L""; m_dirty = true; return S_OK; }
        HRESULT STDMETHODCALLTYPE Resolve(HWND, DWORD) override
        { return m_target.empty() ? S_FALSE : S_OK; }
        HRESULT STDMETHODCALLTYPE SetPath(LPCWSTR value) override
        {
            if (!value || !*value) return E_INVALIDARG;
            m_target = value;
            m_dirty = true;
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE GetClassID(CLSID* value) override
        { if (!value) return E_POINTER; *value = GuestClsidShellLink; return S_OK; }
        HRESULT STDMETHODCALLTYPE IsDirty() override { return m_dirty ? S_OK : S_FALSE; }
        HRESULT STDMETHODCALLTYPE Load(LPCOLESTR fileName, DWORD) override
        {
            if (!fileName || !*fileName) return E_INVALIDARG;
            try
            {
                HANDLE file = BridgeCreateFileW(fileName, GENERIC_READ, FILE_SHARE_READ,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file == INVALID_HANDLE_VALUE)
                    return HRESULT_FROM_WIN32(BridgeGetLastError());
                const auto closeFile = [](void* handle) { BridgeCloseHandle(handle); };
                std::unique_ptr<void, decltype(closeFile)> ownedFile(file, closeFile);
                LARGE_INTEGER size{};
                if (!BridgeGetFileSizeEx(file, &size))
                    return HRESULT_FROM_WIN32(BridgeGetLastError());
                if (size.QuadPart <= 0 || size.QuadPart > MaximumShellLinkSize)
                    return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
                std::vector<BYTE> bytes(static_cast<size_t>(size.QuadPart));
                DWORD read = 0;
                if (!BridgeReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr))
                    return HRESULT_FROM_WIN32(BridgeGetLastError());
                ShellLinkData link;
                if (read != bytes.size() || !ParseShellLink(bytes, link))
                    return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);

                std::wstring currentFile(fileName);
                constexpr DWORD MaxGuestPath = 32768;
                std::vector<wchar_t> canonical(MaxGuestPath);
                const DWORD fullLength = BridgeGetFullPathNameW(
                    fileName, MaxGuestPath, canonical.data(), nullptr);
                if (fullLength && fullLength < MaxGuestPath)
                    currentFile.assign(canonical.data(), fullLength);
                if (link.target.find(L'%') != std::wstring::npos)
                {
                    const DWORD expanded = BridgeExpandEnvironmentStringsW(
                        link.target.c_str(), canonical.data(), MaxGuestPath);
                    if (expanded && expanded <= MaxGuestPath)
                        link.target.assign(canonical.data());
                }
                if (!link.relativePath.empty() && (link.target.empty() ||
                    BridgeGetFileAttributesW(link.target.c_str()) == INVALID_FILE_ATTRIBUTES))
                {
                    const auto separator = currentFile.find_last_of(L"\\/");
                    if (separator != std::wstring::npos)
                    {
                        std::wstring candidate = link.relativePath;
                        if (candidate.find(L':') == std::wstring::npos &&
                            candidate.front() != L'\\' && candidate.front() != L'/')
                            candidate.insert(0, currentFile.substr(0, separator + 1));
                        const DWORD length = BridgeGetFullPathNameW(
                            candidate.c_str(), MaxGuestPath, canonical.data(), nullptr);
                        if (length && length < MaxGuestPath &&
                            (link.target.empty() ||
                             BridgeGetFileAttributesW(canonical.data()) != INVALID_FILE_ATTRIBUTES))
                            link.target.assign(canonical.data(), length);
                    }
                }
                m_target = std::move(link.target);
                m_relativePath = std::move(link.relativePath);
                m_description = std::move(link.description);
                m_workingDirectory = std::move(link.workingDirectory);
                m_arguments = std::move(link.arguments);
                m_iconPath = std::move(link.iconPath);
                m_iconIndex = link.iconIndex;
                m_showCommand = link.showCommand;
                m_hotKey = link.hotKey;
                m_currentFile = std::move(currentFile);
                m_dirty = false;
                return S_OK;
            }
            catch (const std::bad_alloc&)
            {
                return E_OUTOFMEMORY;
            }
        }
        HRESULT STDMETHODCALLTYPE Save(LPCOLESTR fileName, BOOL remember) override
        {
            if (!fileName || !*fileName || m_target.empty()) return E_INVALIDARG;
            const std::vector<BYTE> bytes = Serialize();
            if (bytes.size() > MAXDWORD) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
            HANDLE file = BridgeCreateFileW(fileName, GENERIC_WRITE, FILE_SHARE_READ,
                nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE)
                return HRESULT_FROM_WIN32(BridgeGetLastError());
            DWORD written = 0;
            const BOOL success = BridgeWriteFile(file, bytes.data(),
                static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                written == bytes.size();
            const DWORD error = success ? ERROR_SUCCESS : BridgeGetLastError();
            BridgeCloseHandle(file);
            if (!success) return HRESULT_FROM_WIN32(error == ERROR_SUCCESS ? ERROR_WRITE_FAULT : error);
            if (remember) m_currentFile = fileName;
            m_dirty = false;
            RuntimeDiagnostics::Record(L"COM: saved a virtual Shell Link at " +
                std::wstring(fileName) + L".");
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE SaveCompleted(LPCOLESTR fileName) override
        { if (fileName) m_currentFile = fileName; return S_OK; }
        HRESULT STDMETHODCALLTYPE GetCurFile(LPOLESTR* value) override
        {
            if (!value) return E_POINTER;
            *value = nullptr;
            const size_t bytes = (m_currentFile.size() + 1) * sizeof(wchar_t);
            auto* copy = static_cast<wchar_t*>(BridgeCoTaskMemAlloc(bytes));
            if (!copy) return E_OUTOFMEMORY;
            memcpy(copy, m_currentFile.c_str(), bytes);
            *value = copy;
            return S_OK;
        }

    private:
        void AppendStringData(std::vector<BYTE>* bytes, const std::wstring& value) const
        {
            const WORD count = static_cast<WORD>((std::min)(value.size(),
                static_cast<size_t>(MAXWORD)));
            AppendValue(bytes, count);
            AppendBytes(bytes, value.data(), static_cast<size_t>(count) * sizeof(wchar_t));
        }

        std::vector<BYTE> Serialize() const
        {
            constexpr DWORD HasLinkInfo = 0x00000002;
            constexpr DWORD HasName = 0x00000004;
            constexpr DWORD HasRelativePath = 0x00000008;
            constexpr DWORD HasWorkingDirectory = 0x00000010;
            constexpr DWORD HasArguments = 0x00000020;
            constexpr DWORD HasIconLocation = 0x00000040;
            constexpr DWORD IsUnicode = 0x00000080;

            ShellLinkHeader header{};
            header.flags = HasLinkInfo | IsUnicode;
            if (!m_description.empty()) header.flags |= HasName;
            if (!m_relativePath.empty()) header.flags |= HasRelativePath;
            if (!m_workingDirectory.empty()) header.flags |= HasWorkingDirectory;
            if (!m_arguments.empty()) header.flags |= HasArguments;
            if (!m_iconPath.empty()) header.flags |= HasIconLocation;
            header.iconIndex = m_iconIndex;
            header.showCommand = static_cast<DWORD>(m_showCommand);
            header.hotKey = m_hotKey;

            std::vector<BYTE> bytes;
            AppendValue(&bytes, header);

            ShellLinkInfoHeader info{};
            std::vector<BYTE> linkInfo(sizeof(info), 0);
            info.volumeIdOffset = sizeof(info);
            ShellLinkVolumeHeader volume{};
            const char volumeLabel[] = "Win32Bridge";
            volume.size = sizeof(volume) + sizeof(volumeLabel);
            AppendValue(&linkInfo, volume);
            AppendBytes(&linkInfo, volumeLabel, sizeof(volumeLabel));

            std::string ansiPath;
            const int ansiLength = WideCharToMultiByte(CP_ACP, 0, m_target.c_str(), -1,
                nullptr, 0, nullptr, nullptr);
            if (ansiLength > 0)
            {
                ansiPath.resize(static_cast<size_t>(ansiLength));
                WideCharToMultiByte(CP_ACP, 0, m_target.c_str(), -1,
                    &ansiPath[0], ansiLength, nullptr, nullptr);
            }
            else ansiPath.assign(1, '\0');
            info.localBasePathOffset = static_cast<DWORD>(linkInfo.size());
            AppendBytes(&linkInfo, ansiPath.data(), ansiPath.size());
            info.commonPathSuffixOffset = static_cast<DWORD>(linkInfo.size());
            linkInfo.push_back(0);
            if ((linkInfo.size() & 1) != 0) linkInfo.push_back(0);
            info.localBasePathOffsetUnicode = static_cast<DWORD>(linkInfo.size());
            AppendBytes(&linkInfo, m_target.c_str(), (m_target.size() + 1) * sizeof(wchar_t));
            info.commonPathSuffixOffsetUnicode = static_cast<DWORD>(linkInfo.size());
            const wchar_t empty = L'\0';
            AppendValue(&linkInfo, empty);
            info.size = static_cast<DWORD>(linkInfo.size());
            memcpy(linkInfo.data(), &info, sizeof(info));
            bytes.insert(bytes.end(), linkInfo.begin(), linkInfo.end());

            if (!m_description.empty()) AppendStringData(&bytes, m_description);
            if (!m_relativePath.empty()) AppendStringData(&bytes, m_relativePath);
            if (!m_workingDirectory.empty()) AppendStringData(&bytes, m_workingDirectory);
            if (!m_arguments.empty()) AppendStringData(&bytes, m_arguments);
            if (!m_iconPath.empty()) AppendStringData(&bytes, m_iconPath);
            const DWORD terminalBlock = 0;
            AppendValue(&bytes, terminalBlock);
            return bytes;
        }

        std::atomic<ULONG> m_references{ 1 };
        bool m_dirty = false;
        std::wstring m_target;
        std::wstring m_description;
        std::wstring m_workingDirectory;
        std::wstring m_arguments;
        std::wstring m_iconPath;
        std::wstring m_relativePath;
        std::wstring m_currentFile;
        WORD m_hotKey = 0;
        int m_showCommand = SW_SHOWNORMAL;
        int m_iconIndex = 0;
    };
    bool Name(const std::wstring& value, const wchar_t* expected)
    {
        return _wcsicmp(value.c_str(), expected) == 0;
    }
    bool GuestComAddRef(IUnknown* value)
    {
        __try { value->AddRef(); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    void GuestComRelease(IUnknown* value)
    {
        if (!value) return;
        __try { value->Release(); }
        __except (EXCEPTION_EXECUTE_HANDLER) { }
    }

    struct __declspec(uuid("00000034-0000-0000-C000-000000000046")) GuestInitializeSpy : IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE PreInitialize(DWORD flags, DWORD refs) = 0;
        virtual HRESULT STDMETHODCALLTYPE PostInitialize(HRESULT status, DWORD flags, DWORD refs) = 0;
        virtual HRESULT STDMETHODCALLTYPE PreUninitialize(DWORD refs) = 0;
        virtual HRESULT STDMETHODCALLTYPE PostUninitialize(DWORD refs) = 0;
    };
    struct InitializeSpyRegistration
    {
        ULONGLONG cookie;
        GuestInitializeSpy* spy;
        bool active = true;
        InitializeSpyRegistration(ULONGLONG id, GuestInitializeSpy* object) : cookie(id), spy(object) {}
        ~InitializeSpyRegistration() { GuestComRelease(spy); }
    };
    struct InitializeSpyState
    {
        std::list<InitializeSpyRegistration> entries;
        unsigned walking = 0;
    };

    thread_local InitializeSpyState* g_initializeSpies = nullptr;
    thread_local bool g_releasingInitializeSpies = false;
    std::atomic<ULONGLONG> g_nextInitializeSpyCookie{1};

    template<typename Method, typename... Args>
    HRESULT CallInitializeSpy(GuestInitializeSpy* spy, Method method, Args... args)
    {
        __try { return (spy->*method)(args...); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return CO_E_ERRORINDLL; }
    }

    void RemoveRevokedInitializeSpies(InitializeSpyState& state)
    {
        for (;;)
        {
            const auto revoked = std::find_if(state.entries.begin(), state.entries.end(), [](const auto& entry)
                { return !entry.active; });
            if (revoked == state.entries.end()) return;
            auto* spy = std::exchange(revoked->spy, nullptr);
            state.entries.erase(revoked);
            GuestComRelease(spy);
        }
    }

    template<typename Visitor>
    void VisitInitializeSpies(Visitor visit)
    {
        auto* state = g_initializeSpies;
        if (!state) return;
        ++state->walking;
        for (auto& entry : state->entries)
            if (entry.active) visit(entry.spy);
        if (--state->walking) return;

        // Revoke can be called from a notification, including revoking the
        // currently executing object. Keep those entries alive until it returns.
        RemoveRevokedInitializeSpies(*state);
    }

    HRESULT WINAPI BridgeCoRegisterInitializeSpy(IUnknown* object, ULARGE_INTEGER* cookie) try
    {
        if (!object || !cookie) return E_INVALIDARG;
        if (g_releasingInitializeSpies) return CO_E_NOTINITIALIZED;
        GuestInitializeSpy* spy = nullptr;
        const HRESULT queried = QueryGuestComInterface(object, __uuidof(GuestInitializeSpy), reinterpret_cast<void**>(&spy));
        if (FAILED(queried)) return queried;
        if (!spy) return E_NOINTERFACE;
        std::unique_ptr<IUnknown, decltype(&GuestComRelease)> reference(spy, GuestComRelease);
        if (!g_initializeSpies) g_initializeSpies = new InitializeSpyState;
        ULONGLONG id = 0;
        while (!id) id = g_nextInitializeSpyCookie.fetch_add(1, std::memory_order_relaxed);
        g_initializeSpies->entries.emplace_front(id, spy);
        reference.release();
        cookie->QuadPart = id;
        return S_OK;
    }
    catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

    HRESULT WINAPI BridgeCoRevokeInitializeSpy(ULARGE_INTEGER cookie)
    {
        auto* state = g_initializeSpies;
        if (!state) return E_INVALIDARG;
        const auto entry = std::find_if(state->entries.begin(), state->entries.end(), [&](const auto& item)
            { return item.active && item.cookie == cookie.QuadPart; });
        if (entry == state->entries.end()) return E_INVALIDARG;
        entry->active = false;
        if (!state->walking) RemoveRevokedInitializeSpies(*state);
        return S_OK;
    }
}

void Win32Bridge::Bridge::ReleaseGuestComInitializeSpies()
{
    if (g_releasingInitializeSpies) return;
    g_releasingInitializeSpies = true;
    delete std::exchange(g_initializeSpies, nullptr);
    g_releasingInitializeSpies = false;
}

IErrorInfo* Win32Bridge::Bridge::TakeGuestComErrorInfo()
{
    return std::exchange(g_comErrorInfo, nullptr);
}

void Win32Bridge::Bridge::RestoreGuestComErrorInfo(IErrorInfo* previous)
{
    GuestComRelease(std::exchange(g_comErrorInfo, previous));
}

void Win32Bridge::Bridge::ResetGuestOleState()
{
    // Do not Release stale guest COM objects here.  On abnormal termination
    // their vtables may already point into an unloaded dependency.  Clearing
    // the emulated registration is the process-teardown operation; the guest
    // address space owns the object's remaining storage.
    {
        std::lock_guard<std::mutex> guard(g_dropTargetsLock);
        g_dropTargets.clear();
    }
    EndGuestComApartment();
}

HRESULT WINAPI Win32Bridge::Bridge::BridgeCoInitialize(LPVOID reserved)
{
    return BridgeCoInitializeEx(reserved, COINIT_APARTMENTTHREADED);
}
HRESULT WINAPI Win32Bridge::Bridge::BridgeCoInitializeEx(LPVOID reserved, DWORD flags)
{
    if (reserved || (flags & ~0x0eu) != 0) return E_INVALIDARG;
    VisitInitializeSpies([&](GuestInitializeSpy* spy)
        { CallInitializeSpy(spy, &GuestInitializeSpy::PreInitialize, flags, g_comCount); });
    const DWORD apartment = flags & (COINIT_APARTMENTTHREADED | COINIT_MULTITHREADED);
    HRESULT status = g_comCount && apartment != g_comApartment ? RPC_E_CHANGED_MODE : S_OK;
    if (SUCCEEDED(status) && !g_comCount)
    {
        status = EnterGuestComApartment(apartment);
        if (SUCCEEDED(status)) g_comApartment = apartment;
    }
    if (SUCCEEDED(status)) status = ++g_comCount == 1 ? S_OK : S_FALSE;
    VisitInitializeSpies([&](GuestInitializeSpy* spy)
        { status = CallInitializeSpy(spy, &GuestInitializeSpy::PostInitialize, status, flags, g_comCount); });
    return status;
}
static HRESULT WINAPI GuestRoInitialize(RO_INIT_TYPE type)
{
    // RO_INIT_SINGLETHREADED (0) is hidden by the UWP SDK partition.
    constexpr ULONG singleThreaded=0, multiThreaded=1;
    const ULONG mode=static_cast<ULONG>(type);
    if (mode != singleThreaded && mode != multiThreaded) return E_INVALIDARG;
    return BridgeCoInitializeEx(nullptr, mode == singleThreaded ? COINIT_APARTMENTTHREADED : COINIT_MULTITHREADED);
}
static void WINAPI GuestRoUninitialize() { BridgeCoUninitialize(); }
HRESULT WINAPI Win32Bridge::Bridge::BridgeOleInitialize(LPVOID reserved)
{
    return BridgeCoInitializeEx(reserved, COINIT_APARTMENTTHREADED);
}
void WINAPI Win32Bridge::Bridge::BridgeCoUninitialize()
{
    VisitInitializeSpies([](GuestInitializeSpy* spy)
        { CallInitializeSpy(spy, &GuestInitializeSpy::PreUninitialize, g_comCount); });
    if (g_comCount == 1)
    {
        EndGuestComApartment();
        RestoreGuestComErrorInfo();
    }
    else if (g_comCount) --g_comCount;
    VisitInitializeSpies([](GuestInitializeSpy* spy)
        { CallInitializeSpy(spy, &GuestInitializeSpy::PostUninitialize, g_comCount); });
}
void WINAPI Win32Bridge::Bridge::BridgeOleUninitialize() { BridgeCoUninitialize(); }
LPVOID WINAPI Win32Bridge::Bridge::BridgeCoTaskMemAlloc(SIZE_T size) { return ::CoTaskMemAlloc(size); }
void WINAPI Win32Bridge::Bridge::BridgeCoTaskMemFree(LPVOID memory) { ::CoTaskMemFree(memory); }
static HRESULT CreateBuiltinGuestComInstance(REFCLSID clsid, LPUNKNOWN outer, DWORD, REFIID iid, LPVOID* result)
{
    if (!result) return E_POINTER;
    *result = nullptr;
    if (outer) return CLASS_E_NOAGGREGATION;
    if (IsGuestWicFactoryClass(clsid)) return CreateGuestWicFactory(iid, result);
    if (IsGuestFileDialogClass(clsid))
        return CreateGuestFileDialog(clsid, iid, result);
    if (IsEqualGUID(clsid, GuestClsidShellLink))
    {
        GuestShellLink* link = new (std::nothrow) GuestShellLink();
        if (!link) return E_OUTOFMEMORY;
        const HRESULT status = link->QueryInterface(iid, result);
        link->Release();
        if (SUCCEEDED(status))
            RuntimeDiagnostics::Record(L"COM: created a virtual Shell Link object.");
        return status;
    }
    RuntimeDiagnostics::Record(L"COM: class " + std::to_wstring(clsid.Data1) +
        L" / interface " + std::to_wstring(iid.Data1) + L" is not registered.");
    return REGDB_E_CLASSNOTREG;
}
#include "Bridge/OleActivation.inl"

void WINAPI Win32Bridge::Bridge::BridgeReleaseStgMedium(PVOID value)
{
    if (!value) return;
    auto* medium = static_cast<STGMEDIUM*>(value);
    if (medium->pUnkForRelease)
    {
        GuestComRelease(medium->pUnkForRelease);
    }
    else
    {
        switch (medium->tymed)
        {
        case TYMED_HGLOBAL:
            if (medium->hGlobal) BridgeGlobalFree(medium->hGlobal);
            break;
        case TYMED_GDI:
            if (medium->hBitmap) BridgeDeleteObject(medium->hBitmap);
            break;
        case TYMED_FILE:
            if (medium->lpszFileName) BridgeCoTaskMemFree(medium->lpszFileName);
            break;
        case TYMED_ISTREAM:
            GuestComRelease(medium->pstm);
            break;
        case TYMED_ISTORAGE:
            GuestComRelease(medium->pstg);
            break;
        default:
            break;
        }
    }
    memset(medium, 0, sizeof(*medium));
    medium->tymed = TYMED_NULL;
}
HRESULT WINAPI Win32Bridge::Bridge::BridgeRegisterDragDrop(HWND window, PVOID target)
{
    if (!BridgeIsWindow(window)) return DRAGDROP_E_INVALIDHWND;
    if (!target) return E_INVALIDARG;
    auto* unknown = static_cast<IUnknown*>(target);
    if (!GuestComAddRef(unknown)) return E_UNEXPECTED;
    {
        std::lock_guard<std::mutex> guard(g_dropTargetsLock);
        const ULONG_PTR key = reinterpret_cast<ULONG_PTR>(window);
        if (g_dropTargets.find(key) != g_dropTargets.end())
        {
            GuestComRelease(unknown);
            return DRAGDROP_E_ALREADYREGISTERED;
        }
        g_dropTargets.emplace(key, unknown);
    }
    return S_OK;
}
HRESULT WINAPI Win32Bridge::Bridge::BridgeRevokeDragDrop(HWND window)
{
    IUnknown* target = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_dropTargetsLock);
        const auto found = g_dropTargets.find(reinterpret_cast<ULONG_PTR>(window));
        if (found == g_dropTargets.end()) return DRAGDROP_E_NOTREGISTERED;
        target = found->second;
        g_dropTargets.erase(found);
    }
    GuestComRelease(target);
    return S_OK;
}
HRESULT WINAPI Win32Bridge::Bridge::BridgeDoDragDrop(
    PVOID dataObjectValue, PVOID dropSourceValue, DWORD allowedEffects,
    DWORD* effect)
{
    constexpr DWORD SupportedEffects = 0x00000001u | 0x00000002u |
        0x00000004u; // DROPEFFECT_COPY/MOVE/LINK
    if (!effect) return E_POINTER;
    *effect = 0;
    if (!dataObjectValue || !dropSourceValue) return E_INVALIDARG;
    allowedEffects &= SupportedEffects;
    if (!allowedEffects) return DRAGDROP_S_CANCEL;

    auto* dataObject = static_cast<IDataObject*>(dataObjectValue);
    auto* source = static_cast<GuestIDropSource*>(dropSourceValue);
    GuestIDropTarget* currentTarget = nullptr;
    HWND currentWindow = nullptr;
    DWORD selectedEffect = 0;
    bool escapePressed = false;

    RuntimeDiagnostics::Record(L"OLE: entered the virtual DoDragDrop modal loop.");
    for (;;)
    {
        GuestAbi::Message message{};
        while (BridgePeekMessageW(&message, nullptr, 0, 0, 0x0001u)) // PM_REMOVE
        {
            if (message.message == 0x0012u) // WM_QUIT
            {
                BridgePostQuitMessage(static_cast<int>(message.wParam));
                escapePressed = true;
                break;
            }
            if (message.message == GuestAbi::WmKeyDown &&
                message.wParam == VK_ESCAPE)
                escapePressed = true;
            BridgeTranslateMessage(&message);
            BridgeDispatchMessageW(&message);
        }

        const DWORD keyState = DragKeyState();
        const HRESULT continuation = SafeQueryContinueDrag(source,
            escapePressed ? TRUE : FALSE, keyState);
        if (continuation == DRAGDROP_S_CANCEL || FAILED(continuation))
        {
            if (currentTarget) SafeDragLeave(currentTarget);
            GuestComRelease(currentTarget);
            RuntimeDiagnostics::Record(L"OLE: virtual drag operation cancelled.");
            return continuation == DRAGDROP_S_CANCEL
                ? DRAGDROP_S_CANCEL : continuation;
        }

        POINT point{};
        if (!BridgeGetCursorPos(&point))
        {
            if (currentTarget) SafeDragLeave(currentTarget);
            GuestComRelease(currentTarget);
            return E_UNEXPECTED;
        }
        POINTL pointLong{ point.x, point.y };
        HWND targetWindow = nullptr;
        GuestIDropTarget* target = RegisteredDropTargetAt(point, &targetWindow);
        if (targetWindow != currentWindow || target != currentTarget)
        {
            if (currentTarget) SafeDragLeave(currentTarget);
            GuestComRelease(currentTarget);
            currentTarget = target;
            currentWindow = targetWindow;
            selectedEffect = allowedEffects;
            if (currentTarget && FAILED(SafeDragEnter(currentTarget, dataObject,
                keyState, pointLong, &selectedEffect)))
            {
                GuestComRelease(currentTarget);
                currentTarget = nullptr;
                currentWindow = nullptr;
                selectedEffect = 0;
            }
        }
        else
        {
            GuestComRelease(target);
            if (currentTarget)
            {
                selectedEffect = allowedEffects;
                if (FAILED(SafeDragOver(currentTarget, keyState, pointLong,
                    &selectedEffect)))
                    selectedEffect = 0;
            }
        }
        selectedEffect &= allowedEffects;
        const HRESULT feedback = SafeGiveFeedback(source, selectedEffect);
        if (FAILED(feedback))
        {
            if (currentTarget) SafeDragLeave(currentTarget);
            GuestComRelease(currentTarget);
            return feedback;
        }

        if (continuation == DRAGDROP_S_DROP)
        {
            HRESULT result = DRAGDROP_S_CANCEL;
            if (currentTarget && selectedEffect)
            {
                DWORD droppedEffect = selectedEffect;
                const HRESULT dropped = SafeDrop(currentTarget, dataObject,
                    keyState, pointLong, &droppedEffect);
                if (SUCCEEDED(dropped))
                {
                    *effect = droppedEffect & allowedEffects;
                    result = DRAGDROP_S_DROP;
                }
                else result = dropped;
            }
            else if (currentTarget) SafeDragLeave(currentTarget);
            GuestComRelease(currentTarget);
            RuntimeDiagnostics::Record(L"OLE: virtual drag operation left its modal loop.");
            return result;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}
BSTR WINAPI Win32Bridge::Bridge::BridgeSysAllocString(LPCOLESTR value) { return ::SysAllocString(value); }
BSTR WINAPI Win32Bridge::Bridge::BridgeSysAllocStringLen(const OLECHAR* value, UINT length) { return ::SysAllocStringLen(value, length); }
BSTR WINAPI Win32Bridge::Bridge::BridgeSysAllocStringByteLen(LPCSTR value, UINT length) { return ::SysAllocStringByteLen(value, length); }
void WINAPI Win32Bridge::Bridge::BridgeSysFreeString(BSTR value) { ::SysFreeString(value); }
UINT WINAPI Win32Bridge::Bridge::BridgeSysStringLen(BSTR value) { return ::SysStringLen(value); }
UINT WINAPI Win32Bridge::Bridge::BridgeSysStringByteLen(BSTR value) { return ::SysStringByteLen(value); }
HRESULT WINAPI Win32Bridge::Bridge::BridgeVariantClear(VARIANTARG* value) { return value ? ::VariantClear(value) : E_INVALIDARG; }
HRESULT WINAPI Win32Bridge::Bridge::BridgeVariantCopy(VARIANTARG* destination, const VARIANTARG* source) { return destination && source ? ::VariantCopy(destination, source) : E_INVALIDARG; }
namespace
{
    // IMalloc's desktop vtable. Allocation and freeing use the same UWP
    // task allocator as CoTaskMem and native COM output parameters.
    struct __declspec(uuid("00000002-0000-0000-C000-000000000046")) GuestTaskAllocator : IUnknown
    {
        virtual void* STDMETHODCALLTYPE Alloc(SIZE_T) = 0;
        virtual void* STDMETHODCALLTYPE Realloc(void*, SIZE_T) = 0;
        virtual void STDMETHODCALLTYPE Free(void*) = 0;
        virtual SIZE_T STDMETHODCALLTYPE GetSize(void*) = 0;
        virtual int STDMETHODCALLTYPE DidAlloc(void*) = 0;
        virtual void STDMETHODCALLTYPE HeapMinimize() = 0;
    };

    class ComTaskAllocator final : public GuestTaskAllocator
    {
    public:
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
        {
            if (!result) return E_POINTER;
            *result = nullptr;
            if (iid != __uuidof(IUnknown) && iid != __uuidof(GuestTaskAllocator)) return E_NOINTERFACE;
            *result = static_cast<GuestTaskAllocator*>(this);
            AddRef();
            return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
        ULONG STDMETHODCALLTYPE Release() override { return 1; }
        void* STDMETHODCALLTYPE Alloc(SIZE_T bytes) override { return ::CoTaskMemAlloc(bytes); }
        void* STDMETHODCALLTYPE Realloc(void* memory, SIZE_T bytes) override { return ::CoTaskMemRealloc(memory, bytes); }
        void STDMETHODCALLTYPE Free(void* memory) override { ::CoTaskMemFree(memory); }
        SIZE_T STDMETHODCALLTYPE GetSize(void* memory) override
        {
            if (!memory) return static_cast<SIZE_T>(-1);
            // GetSize only accepts a live block owned by the task allocator.
            __try { return ::HeapSize(::GetProcessHeap(), 0, memory); }
            __except (EXCEPTION_EXECUTE_HANDLER) { return static_cast<SIZE_T>(-1); }
        }
        int STDMETHODCALLTYPE DidAlloc(void*) override
        {
            // DidAlloc permits arbitrary pointers. Without the desktop heap
            // validation API, allocation provenance is indeterminate.
            return -1;
        }
        void STDMETHODCALLTYPE HeapMinimize() override {}
    };

    HRESULT WINAPI BridgeCoGetMalloc(DWORD context, GuestTaskAllocator** result)
    {
        if (!result) return E_INVALIDARG;
        *result = nullptr;
        constexpr DWORD taskContext = 1;
        if (context != taskContext) return E_INVALIDARG;
        static ComTaskAllocator allocator;
        *result = &allocator;
        allocator.AddRef();
        return S_OK;
    }

    HRESULT WINAPI BridgeCoFileTimeNow(FILETIME* time)
    {
        if (!time) return E_INVALIDARG;
        BridgeGetSystemTimeAsFileTime(time);
        return S_OK;
    }

    class ErrorInformation final : public IErrorInfo, public ICreateErrorInfo, public ISupportErrorInfo
    {
    public:
        ~ErrorInformation()
        {
            ::SysFreeString(m_source);
            ::SysFreeString(m_description);
            ::SysFreeString(m_helpFile);
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
        {
            if (!result) return E_POINTER;
            *result = nullptr;
            if (iid == __uuidof(IUnknown) || iid == __uuidof(IErrorInfo)) *result = static_cast<IErrorInfo*>(this);
            else if (iid == __uuidof(ICreateErrorInfo)) *result = static_cast<ICreateErrorInfo*>(this);
            else if (iid == __uuidof(ISupportErrorInfo)) *result = static_cast<ISupportErrorInfo*>(this);
            else return E_NOINTERFACE;
            AddRef();
            return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG refs = --m_refs;
            if (!refs) delete this;
            return refs;
        }
        HRESULT STDMETHODCALLTYPE GetGUID(GUID* guid) override
        {
            if (!guid) return E_INVALIDARG;
            std::lock_guard<std::mutex> guard(m_mutex);
            *guid = m_guid;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE GetSource(BSTR* result) override { return CopyString(m_source, result); }
        HRESULT STDMETHODCALLTYPE GetDescription(BSTR* result) override { return CopyString(m_description, result); }
        HRESULT STDMETHODCALLTYPE GetHelpFile(BSTR* result) override { return CopyString(m_helpFile, result); }
        HRESULT STDMETHODCALLTYPE GetHelpContext(DWORD* context) override
        {
            if (!context) return E_INVALIDARG;
            std::lock_guard<std::mutex> guard(m_mutex);
            *context = m_helpContext;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE SetGUID(REFGUID guid) override
        {
            std::lock_guard<std::mutex> guard(m_mutex);
            m_guid = guid;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE SetSource(LPOLESTR source) override { return ReplaceString(m_source, source); }
        HRESULT STDMETHODCALLTYPE SetDescription(LPOLESTR description) override { return ReplaceString(m_description, description); }
        HRESULT STDMETHODCALLTYPE SetHelpFile(LPOLESTR file) override { return ReplaceString(m_helpFile, file); }
        HRESULT STDMETHODCALLTYPE SetHelpContext(DWORD context) override
        {
            std::lock_guard<std::mutex> guard(m_mutex);
            m_helpContext = context;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE InterfaceSupportsErrorInfo(REFIID iid) override
        {
            std::lock_guard<std::mutex> guard(m_mutex);
            return iid == m_guid ? S_OK : S_FALSE;
        }

    private:
        HRESULT CopyString(const BSTR& source, BSTR* result)
        {
            if (!result) return E_INVALIDARG;
            std::lock_guard<std::mutex> guard(m_mutex);
            *result = source ? ::SysAllocStringLen(source, ::SysStringLen(source)) : nullptr;
            return source && !*result ? E_OUTOFMEMORY : S_OK;
        }
        HRESULT ReplaceString(BSTR& target, LPCOLESTR value)
        {
            BSTR copy = value ? ::SysAllocString(value) : nullptr;
            if (value && !copy) return E_OUTOFMEMORY;
            std::lock_guard<std::mutex> guard(m_mutex);
            ::SysFreeString(std::exchange(target, copy));
            return S_OK;
        }

        std::atomic<ULONG> m_refs{1};
        std::mutex m_mutex;
        GUID m_guid{};
        BSTR m_source = nullptr;
        BSTR m_description = nullptr;
        BSTR m_helpFile = nullptr;
        DWORD m_helpContext = 0;
    };

    HRESULT WINAPI BridgeCreateErrorInfo(ICreateErrorInfo** result)
    {
        if (!result) return E_INVALIDARG;
        *result = new (std::nothrow) ErrorInformation;
        return *result ? S_OK : E_OUTOFMEMORY;
    }

    HRESULT WINAPI BridgeGetErrorInfo(ULONG reserved, IErrorInfo** result)
    {
        if (!result) return E_INVALIDARG;
        *result = nullptr;
        if (reserved) return E_INVALIDARG;
        *result = TakeGuestComErrorInfo();
        return *result ? S_OK : S_FALSE;
    }

    HRESULT WINAPI BridgeSetErrorInfo(ULONG reserved, IErrorInfo* error)
    {
        if (reserved || (error && !GuestComAddRef(error))) return E_INVALIDARG;
        RestoreGuestComErrorInfo(error);
        return S_OK;
    }

    HRESULT WINAPI BridgeDispGetParam(DISPPARAMS* parameters, UINT position, VARTYPE type,
        VARIANT* result, UINT* argumentError)
    {
        if (!parameters || !result || parameters->cNamedArgs > parameters->cArgs ||
            (parameters->cArgs && !parameters->rgvarg) ||
            (parameters->cNamedArgs && !parameters->rgdispidNamedArgs)) return E_INVALIDARG;

        UINT index = 0;
        while (index < parameters->cNamedArgs &&
            static_cast<UINT>(parameters->rgdispidNamedArgs[index]) != position) ++index;
        if (index == parameters->cNamedArgs)
        {
            if (position >= parameters->cArgs - parameters->cNamedArgs) return DISP_E_PARAMNOTFOUND;
            index = parameters->cArgs - position - 1;
        }
        const HRESULT status = ::VariantChangeType(result, parameters->rgvarg + index, 0, type);
        if (FAILED(status) && argumentError) *argumentError = index;
        return status;
    }

    HRESULT WINAPI BridgeDispGetIDsOfNames(ITypeInfo* info, LPOLESTR* names, UINT count, DISPID* ids)
    {
        if (!info || !names || !ids || !count) return E_INVALIDARG;
        return info->GetIDsOfNames(names, count, ids);
    }

    class StandardDispatch final : public IDispatch
    {
        // The inner IUnknown owns the aggregate. The public IDispatch uses the
        // controlling IUnknown for identity and reference counting.
        class InnerUnknown final : public IUnknown
        {
        public:
            explicit InnerUnknown(StandardDispatch& dispatch) : m_dispatch(dispatch) {}

            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
            {
                if (!result) return E_POINTER;
                *result = nullptr;
                if (iid == __uuidof(IUnknown))
                {
                    *result = static_cast<IUnknown*>(this);
                    AddRef();
                }
                else if (iid == __uuidof(IDispatch))
                {
                    *result = static_cast<IDispatch*>(&m_dispatch);
                    m_dispatch.AddRef();
                }
                else return E_NOINTERFACE;
                return S_OK;
            }
            ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }
            ULONG STDMETHODCALLTYPE Release() override
            {
                const ULONG refs = --m_refs;
                if (!refs) delete &m_dispatch;
                return refs;
            }

        private:
            StandardDispatch& m_dispatch;
            std::atomic<ULONG> m_refs{1};
        } m_inner;

    public:
        StandardDispatch(IUnknown* outer, void* object, ITypeInfo* info)
            : m_inner(*this), m_outer(outer ? outer : &m_inner), m_object(object), m_info(info)
        {
            m_info->AddRef();
        }
        ~StandardDispatch() { m_info->Release(); }
        IUnknown* Inner() { return &m_inner; }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
        {
            return m_outer->QueryInterface(iid, result);
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return m_outer->AddRef(); }
        ULONG STDMETHODCALLTYPE Release() override { return m_outer->Release(); }
        HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* count) override
        {
            if (!count) return E_POINTER;
            *count = 1;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT index, LCID, ITypeInfo** info) override
        {
            if (!info) return E_POINTER;
            *info = nullptr;
            if (index) return DISP_E_BADINDEX;
            m_info->AddRef();
            *info = m_info;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID iid, LPOLESTR* names, UINT count, LCID, DISPID* ids) override
        {
            if (iid != GUID{}) return DISP_E_UNKNOWNINTERFACE;
            return BridgeDispGetIDsOfNames(m_info, names, count, ids);
        }
        HRESULT STDMETHODCALLTYPE Invoke(DISPID member, REFIID iid, LCID, WORD flags, DISPPARAMS* parameters,
            VARIANT* result, EXCEPINFO* exception, UINT* argumentError) override
        {
            if (iid != GUID{}) return DISP_E_UNKNOWNINTERFACE;
            return ::DispInvoke(m_object, m_info, member, flags, parameters, result, exception, argumentError);
        }

    private:
        IUnknown* const m_outer;
        void* const m_object;
        ITypeInfo* const m_info;
    };

    HRESULT WINAPI BridgeCreateStdDispatch(IUnknown* outer, void* object, ITypeInfo* info, IUnknown** result)
    {
        if (!result) return E_INVALIDARG;
        *result = nullptr;
        if (!object || !info) return E_INVALIDARG;
        auto* dispatch = new (std::nothrow) StandardDispatch(outer, object, info);
        if (!dispatch) return E_OUTOFMEMORY;
        *result = dispatch->Inner();
        return S_OK;
    }

    HRESULT WINAPI BridgeCreateStreamOnHGlobal(HGLOBAL memory, BOOL deleteOnRelease, IStream** stream)
    {
        if (Win32Bridge::Bridge::IsGuestResourceMemory(memory))
        {
            if (stream) *stream = nullptr;
            return E_INVALIDARG;
        }
        return ::CreateStreamOnHGlobal(memory, deleteOnRelease, stream);
    }

    HRESULT WINAPI BridgeCreateILockBytesOnHGlobal(HGLOBAL memory, BOOL deleteOnRelease, ILockBytes** bytes)
    {
        if (IsGuestResourceMemory(memory))
        {
            if (bytes) *bytes = nullptr;
            return E_INVALIDARG;
        }
        return ::CreateILockBytesOnHGlobal(memory, deleteOnRelease, bytes);
    }

    HRESULT WINAPI BridgeStgCreateDocfile(LPCOLESTR path, DWORD mode, DWORD reserved, IStorage** storage)
    {
        if (!storage) return STG_E_INVALIDPOINTER;
        *storage = nullptr;
        if (reserved) return STG_E_INVALIDPARAMETER;
        constexpr DWORD allowed = 3 | STGM_SHARE_EXCLUSIVE | STGM_CREATE | STGM_TRANSACTED | STGM_DELETEONRELEASE;
        const DWORD access = mode & 3;
        if ((mode & ~allowed) || (mode & 0x70) != STGM_SHARE_EXCLUSIVE ||
            (access != STGM_WRITE && access != STGM_READWRITE)) return STG_E_INVALIDFLAG;

        ILockBytes* bytes = nullptr;
        DWORD disposition = (mode & STGM_CREATE) ? OPEN_ALWAYS : CREATE_NEW;
        wchar_t temporary[MAX_PATH]{};
        if (!path)
        {
            const DWORD length = BridgeGetTempPathW(ARRAYSIZE(temporary), temporary);
            if (!length || length > ARRAYSIZE(temporary) - 39) return STG_E_PATHNOTFOUND;
            GUID id{};
            const HRESULT generated = ::CoCreateGuid(&id);
            if (FAILED(generated)) return generated;
            if (!::StringFromGUID2(id, temporary + length, ARRAYSIZE(temporary) - length))
                return STG_E_INVALIDNAME;
            path = temporary;
            disposition = CREATE_NEW;
        }
        HRESULT hr = OpenGuestFileLockBytes(path, mode, 0, disposition, &bytes);
        if (FAILED(hr)) return hr;
        // Disposition and deletion are enforced by the virtual file handle.
        const DWORD byteMode = (mode & ~STGM_DELETEONRELEASE) | STGM_CREATE;
        hr = ::StgCreateDocfileOnILockBytes(bytes, byteMode, 0, storage);
        bytes->Release();
        return hr;
    }

    HRESULT OpenCompoundStorage(LPCOLESTR path, DWORD mode, SNB exclude, IStorage** storage, ULONG* sectorSize)
    {
        constexpr DWORD allowed = 3 | 0x70 | STGM_TRANSACTED;
        const DWORD access = mode & 3;
        const DWORD sharing = mode & 0x70;
        // File sharing admits concurrent readers. Writers take exclusive access
        // because the byte array has no LOCK_ONLYONCE transaction coordination.
        if ((mode & ~allowed) || access == 3 ||
            (sharing != STGM_SHARE_EXCLUSIVE && !(sharing == STGM_SHARE_DENY_WRITE && access == STGM_READ)))
            return STG_E_INVALIDFLAG;

        ILockBytes* bytes = nullptr;
        HRESULT hr = OpenGuestFileLockBytes(path, mode, sharing == STGM_SHARE_DENY_WRITE ? FILE_SHARE_READ : 0,
            OPEN_EXISTING, &bytes);
        if (FAILED(hr)) return hr;
        ULONG sector = 0;
        if (sectorSize)
        {
            // CFB stores the little-endian sector shift at header offset 0x1e.
            ULARGE_INTEGER offset{};
            offset.QuadPart = 0x1e;
            BYTE shift[2]{};
            ULONG read = 0;
            hr = bytes->ReadAt(offset, shift, sizeof(shift), &read);
            if (SUCCEEDED(hr))
            {
                if (read != sizeof(shift) || shift[1] || (shift[0] != 9 && shift[0] != 12))
                    hr = STG_E_INVALIDHEADER;
                else
                    sector = 1u << shift[0];
            }
        }
        if (SUCCEEDED(hr)) hr = ::StgOpenStorageOnILockBytes(bytes, nullptr, mode, exclude, 0, storage);
        if (SUCCEEDED(hr) && sectorSize) *sectorSize = sector;
        bytes->Release();
        return hr;
    }

    HRESULT WINAPI BridgeStgOpenStorage(LPCOLESTR path, IStorage* priority, DWORD mode,
        SNB exclude, DWORD reserved, IStorage** storage)
    {
        if (!storage) return STG_E_INVALIDPOINTER;
        *storage = nullptr;
        if (reserved) return STG_E_INVALIDPARAMETER;
        if (priority) return STG_E_INVALIDFUNCTION;
        return OpenCompoundStorage(path, mode, exclude, storage, nullptr);
    }

    bool ValidDocfileOptions(const STGOPTIONS* options)
    {
        return options->usVersion >= 1 && options->usVersion <= STGOPTIONS_VERSION && !options->reserved;
    }

    bool CompoundStorageInterface(REFIID iid)
    {
        return iid == __uuidof(IUnknown) || iid == __uuidof(IStorage) || iid == __uuidof(IPropertySetStorage);
    }

    HRESULT WINAPI BridgeStgCreateStorageEx(LPCOLESTR path, DWORD mode, DWORD format, DWORD attributes,
        STGOPTIONS* options, PSECURITY_DESCRIPTOR security, REFIID iid, void** result)
    {
        if (!result) return STG_E_INVALIDPOINTER;
        *result = nullptr;
        if (format != STGFMT_STORAGE && format != STGFMT_DOCFILE) return STG_E_INVALIDPARAMETER;
        if (attributes || security) return STG_E_INVALIDPARAMETER;
        if (format == STGFMT_DOCFILE && options)
        {
            if (!ValidDocfileOptions(options) || (options->ulSectorSize != 512 && options->ulSectorSize != 4096))
                return STG_E_INVALIDPARAMETER;
            // StgCreateDocfileOnILockBytes uses the standard 512-byte format.
            if (options->ulSectorSize != 512) return STG_E_INVALIDFUNCTION;
#if STGOPTIONS_VERSION >= 2
            if (options->usVersion >= 2 && options->pwcsTemplateFile) return STG_E_INVALIDFUNCTION;
#endif
        }
        if (!CompoundStorageInterface(iid)) return E_NOINTERFACE;
        IStorage* storage = nullptr;
        const HRESULT created = BridgeStgCreateDocfile(path, mode, 0, &storage);
        if (FAILED(created)) return created;
        const HRESULT queried = storage->QueryInterface(iid, result);
        storage->Release();
        return queried;
    }

    HRESULT WINAPI BridgeStgOpenStorageEx(LPCOLESTR path, DWORD mode, DWORD format, DWORD attributes,
        STGOPTIONS* options, PSECURITY_DESCRIPTOR security, REFIID iid, void** result)
    {
        if (!result) return STG_E_INVALIDPOINTER;
        *result = nullptr;
        if (format != STGFMT_STORAGE && format != STGFMT_DOCFILE && format != STGFMT_ANY)
            return STG_E_INVALIDPARAMETER;
        if (attributes || security || (options && (format != STGFMT_DOCFILE || !ValidDocfileOptions(options))))
            return STG_E_INVALIDPARAMETER;
        if (!CompoundStorageInterface(iid)) return E_NOINTERFACE;
        IStorage* storage = nullptr;
        ULONG sector = 0;
        ULONG* sectorSize = options && iid != __uuidof(IPropertySetStorage) ? &sector : nullptr;
        HRESULT hr = OpenCompoundStorage(path, mode, nullptr, &storage, sectorSize);
        if (FAILED(hr)) return hr;
        hr = storage->QueryInterface(iid, result);
        storage->Release();
        if (SUCCEEDED(hr) && sectorSize) options->ulSectorSize = sector;
        return hr;
    }

    HRESULT WINAPI BridgeStgIsStorageFile(LPCOLESTR path)
    {
        ILockBytes* bytes = nullptr;
        HRESULT hr = OpenGuestFileLockBytes(path, STGM_READ | STGM_SHARE_DENY_NONE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, &bytes);
        if (FAILED(hr)) return hr;
        hr = ::StgIsStorageILockBytes(bytes);
        bytes->Release();
        return hr;
    }
}

ImportResolution Win32Bridge::Bridge::ResolveOleImport(const ImportedSymbol& symbol)
{
    auto result = CompatibilityCatalog::Resolve(symbol);
    if ((Name(symbol.library, L"ole32.dll") || Name(symbol.library, L"combase.dll")) && !symbol.importedByOrdinal)
    {
        if (Name(symbol.name, L"RoInitialize")) result.targetAddress = reinterpret_cast<ULONGLONG>(&GuestRoInitialize);
        else if (Name(symbol.name, L"RoUninitialize")) result.targetAddress = reinterpret_cast<ULONGLONG>(&GuestRoUninitialize);
        else if (Name(symbol.name, L"coinitialize")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoInitialize);
        else if (Name(symbol.name, L"coinitializeex")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoInitializeEx);
        else if (Name(symbol.name, L"oleinitialize")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOleInitialize);
        else if (Name(symbol.name, L"couninitialize")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoUninitialize);
        else if (Name(symbol.name, L"CoRegisterInitializeSpy")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoRegisterInitializeSpy);
        else if (Name(symbol.name, L"CoRevokeInitializeSpy")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoRevokeInitializeSpy);
        else if (Name(symbol.name, L"oleuninitialize")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOleUninitialize);
        else if (Name(symbol.name, L"CreateErrorInfo")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateErrorInfo);
        else if (Name(symbol.name, L"GetErrorInfo")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetErrorInfo);
        else if (Name(symbol.name, L"SetErrorInfo")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetErrorInfo);
        else if (Name(symbol.name, L"cotaskmemalloc")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoTaskMemAlloc);
        else if (Name(symbol.name, L"CoGetMalloc")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoGetMalloc);
        else if (Name(symbol.name, L"CoFileTimeNow")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoFileTimeNow);
        else if (Name(symbol.name, L"CoGetCurrentProcess")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoGetCurrentProcess);
        else if (Name(symbol.name, L"cotaskmemfree")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoTaskMemFree);
        else if (Name(symbol.name, L"createstreamonhglobal")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateStreamOnHGlobal);
        else if (Name(symbol.name, L"gethglobalfromstream")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::GetHGlobalFromStream);
        else if (Name(symbol.name, L"createilockbytesonhglobal")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateILockBytesOnHGlobal);
        else if (Name(symbol.name, L"gethglobalfromilockbytes")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::GetHGlobalFromILockBytes);
        else if (Name(symbol.name, L"stgcreatedocfileonilockbytes")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::StgCreateDocfileOnILockBytes);
        else if (Name(symbol.name, L"stgopenstorageonilockbytes")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::StgOpenStorageOnILockBytes);
        else if (Name(symbol.name, L"stgisstorageilockbytes")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::StgIsStorageILockBytes);
        else if (Name(symbol.name, L"stgcreatedocfile")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeStgCreateDocfile);
        else if (Name(symbol.name, L"stgopenstorage")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeStgOpenStorage);
        else if (Name(symbol.name, L"stgisstoragefile")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeStgIsStorageFile);
        else if (Name(symbol.name, L"stgcreatestorageex")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeStgCreateStorageEx);
        else if (Name(symbol.name, L"stgopenstorageex")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeStgOpenStorageEx);
        else if (Name(symbol.name, L"stgcreatepropstg")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::StgCreatePropStg);
        else if (Name(symbol.name, L"stgopenpropstg")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::StgOpenPropStg);
        else if (Name(symbol.name, L"stgcreatepropsetstg")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::StgCreatePropSetStg);
        else if (Name(symbol.name, L"fmtidtopropstgname")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::FmtIdToPropStgName);
        else if (Name(symbol.name, L"propstgnametofmtid")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::PropStgNameToFmtId);
        else if (Name(symbol.name, L"propvariantcopy")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::PropVariantCopy);
        else if (Name(symbol.name, L"propvariantchangetype")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::PropVariantChangeType);
        else if (Name(symbol.name, L"propvariantclear")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::PropVariantClear);
        else if (Name(symbol.name, L"freepropvariantarray")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::FreePropVariantArray);
        else if (Name(symbol.name, L"readclassstg")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::ReadClassStg);
        else if (Name(symbol.name, L"writeclassstg")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::WriteClassStg);
        else if (Name(symbol.name, L"readclassstm")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::ReadClassStm);
        else if (Name(symbol.name, L"writeclassstm")) result.targetAddress = reinterpret_cast<ULONGLONG>(&::WriteClassStm);
        else if (Name(symbol.name, L"cocreateinstance")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoCreateInstance);
        else if (Name(symbol.name, L"releasestgmedium")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeReleaseStgMedium);
        else if (Name(symbol.name, L"registerdragdrop")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegisterDragDrop);
        else if (Name(symbol.name, L"revokedragdrop")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRevokeDragDrop);
        else if (Name(symbol.name, L"dodragdrop")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDoDragDrop);
        else if (Name(symbol.name, L"clsidfromprogid")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCLSIDFromProgID);
        else if (Name(symbol.name, L"cogetclassobject")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoGetClassObject);
        else if (Name(symbol.name, L"CoRegisterClassObject")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoRegisterClassObject);
        else if (Name(symbol.name, L"CoRevokeClassObject")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoRevokeClassObject);
        else if (Name(symbol.name, L"CoSuspendClassObjects")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoSuspendClassObjects);
        else if (Name(symbol.name, L"CoResumeClassObjects")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoResumeClassObjects);
        else if (Name(symbol.name, L"CoGetApartmentType")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoGetApartmentType);
        else if (Name(symbol.name, L"CoRegisterMessageFilter")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoRegisterMessageFilter);
        else if (Name(symbol.name, L"CoRegisterPSClsid")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoRegisterPSClsid);
        else if (Name(symbol.name, L"CoGetPSClsid")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoGetPSClsid);
        else if (Name(symbol.name, L"CoGetTreatAsClass")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoGetTreatAsClass);
        else if (Name(symbol.name, L"CoTreatAsClass")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoTreatAsClass);
        else if (Name(symbol.name, L"CoGetContextToken")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoGetContextToken);
        else if (Name(symbol.name, L"CoGetObjectContext")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoGetObjectContext);
        else if (Name(symbol.name, L"CoGetCurrentLogicalThreadId")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoGetCurrentLogicalThreadId);
        else if (Name(symbol.name, L"CoWaitForMultipleHandles")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoWaitForMultipleHandles);
        else if (Name(symbol.name, L"CoWaitForMultipleObjects")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoWaitForMultipleObjects);
        else if (Name(symbol.name, L"CoIncrementMTAUsage")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoIncrementMTAUsage);
        else if (Name(symbol.name, L"CoDecrementMTAUsage")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoDecrementMTAUsage);
        else if (Name(symbol.name, L"clsidfromprogidex")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCLSIDFromProgID);
        else if (Name(symbol.name, L"clsidfromstring")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCLSIDFromString);
        else if (Name(symbol.name, L"iidfromstring")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIIDFromString);
        else if (Name(symbol.name, L"stringfromguid2")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeStringFromGUID2);
        else if (Name(symbol.name, L"stringfromclsid") || Name(symbol.name, L"stringfromiid")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeStringFromCLSID);
        else if (Name(symbol.name, L"progidfromclsid")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeProgIDFromCLSID);
        else if (Name(symbol.name, L"cocreateguid")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoCreateGuid);
        else if (Name(symbol.name, L"cotaskmemrealloc")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoTaskMemRealloc);
        else if (Name(symbol.name, L"cocreateinstanceex")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoCreateInstanceEx);
        else if (Name(symbol.name, L"CoGetInstanceFromFile")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoGetInstanceFromFile);
        else if (Name(symbol.name, L"CoGetInstanceFromIStorage")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCoGetInstanceFromIStorage);
        else if (Name(symbol.name, L"GetClassFile")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClassFile);
        else if (Name(symbol.name, L"isequalguid") || Name(symbol.name, L"isequalclsid") || Name(symbol.name, L"isequaliid")) result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsEqualGuid);
    }
    else if (Name(symbol.library, L"propsys.dll") && !symbol.importedByOrdinal)
    {
        // Only in-memory property data and stores. File handlers require guest VFS routing.
        if (symbol.name == L"InitPropVariantFromCLSID") result.targetAddress = reinterpret_cast<ULONGLONG>(&::InitPropVariantFromCLSID);
        else if (symbol.name == L"InitPropVariantFromFileTime") result.targetAddress = reinterpret_cast<ULONGLONG>(&::InitPropVariantFromFileTime);
        else if (symbol.name == L"InitVariantFromBuffer") result.targetAddress = reinterpret_cast<ULONGLONG>(&::InitVariantFromBuffer);
        else if (symbol.name == L"PSCreateAdapterFromPropertyStore") result.targetAddress = reinterpret_cast<ULONGLONG>(&::PSCreateAdapterFromPropertyStore);
        else if (symbol.name == L"PSCreateMemoryPropertyStore") result.targetAddress = reinterpret_cast<ULONGLONG>(&::PSCreateMemoryPropertyStore);
        else if (symbol.name == L"PSCreatePropertyStoreFromObject") result.targetAddress = reinterpret_cast<ULONGLONG>(&::PSCreatePropertyStoreFromObject);
        else if (symbol.name == L"PropVariantChangeType") result.targetAddress = reinterpret_cast<ULONGLONG>(&::PropVariantChangeType);
        else if (symbol.name == L"PropVariantCompareEx") result.targetAddress = reinterpret_cast<ULONGLONG>(&::PropVariantCompareEx);
        else if (symbol.name == L"PropVariantToBSTR") result.targetAddress = reinterpret_cast<ULONGLONG>(&::PropVariantToBSTR);
        else if (symbol.name == L"PropVariantToBoolean") result.targetAddress = reinterpret_cast<ULONGLONG>(&::PropVariantToBoolean);
        else if (symbol.name == L"PropVariantToGUID") result.targetAddress = reinterpret_cast<ULONGLONG>(&::PropVariantToGUID);
        else if (symbol.name == L"PropVariantToStringAlloc") result.targetAddress = reinterpret_cast<ULONGLONG>(&::PropVariantToStringAlloc);
        else if (symbol.name == L"PropVariantToStringWithDefault") result.targetAddress = reinterpret_cast<ULONGLONG>(&::PropVariantToStringWithDefault);
        else if (symbol.name == L"PropVariantToVariant") result.targetAddress = reinterpret_cast<ULONGLONG>(&::PropVariantToVariant);
        else if (symbol.name == L"VariantToGUID") result.targetAddress = reinterpret_cast<ULONGLONG>(&::VariantToGUID);
        else if (symbol.name == L"VariantToPropVariant") result.targetAddress = reinterpret_cast<ULONGLONG>(&::VariantToPropVariant);
    }
    else if (Name(symbol.library, L"oleaut32.dll"))
    {
        ImportedSymbol named = symbol;
        if (symbol.importedByOrdinal) ExportAliases::Redirect(symbol, &named);
        if (!named.importedByOrdinal && Name(named.library, L"oleaut32.dll"))
        {
            if (named.name == L"SysAllocString") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSysAllocString);
            else if (named.name == L"SysAllocStringLen") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSysAllocStringLen);
            else if (named.name == L"SysAllocStringByteLen") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSysAllocStringByteLen);
            else if (named.name == L"SysFreeString") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSysFreeString);
            else if (named.name == L"SysStringLen") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSysStringLen);
            else if (named.name == L"SysStringByteLen") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSysStringByteLen);
            else if (named.name == L"VarCmp")
            {
                using Compare = HRESULT (WINAPI*)(LPVARIANT, LPVARIANT, LCID, ULONG);
                result.targetAddress = reinterpret_cast<ULONGLONG>(static_cast<Compare>(&::VarCmp));
            }
            else if (named.name == L"VariantClear") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeVariantClear);
            else if (named.name == L"VariantCopy") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeVariantCopy);
            else if (named.name == L"DispGetParam") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDispGetParam);
            else if (named.name == L"DispGetIDsOfNames") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDispGetIDsOfNames);
            else if (named.name == L"CreateStdDispatch") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateStdDispatch);
            else if (named.name == L"CreateErrorInfo") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateErrorInfo);
            else if (named.name == L"GetErrorInfo") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetErrorInfo);
            else if (named.name == L"SetErrorInfo") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetErrorInfo);
        }
        if (!result.targetAddress)
        {
            const auto automation = ResolveAutomationDataImport(symbol);
            if (automation.targetAddress) return automation;
        }
    }
    if (result.targetAddress)
    {
        result.disposition = ImportDisposition::NeedsBridge;
        result.note = Name(symbol.library, L"oleaut32.dll")
            ? L"OLE Automation adapter backed by the bridge/runtime automation allocator."
            : L"Isolated guest COM/OLE adapter; host COM registration is not exposed.";
    }
    return result;
}
