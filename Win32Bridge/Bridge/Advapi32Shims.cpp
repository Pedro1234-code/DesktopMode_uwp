#include "pch.h"
#include "Bridge/Advapi32Shims.h"
#include "Bridge/GuestRegistry.h"
#include "Bridge/GuestKernel.h"
#include "Bridge/GuestModule.h"
#include "Bridge/Kernel32Shims.h"

#include <climits>
#include <new>
#include <string>
#include <atomic>
#include <type_traits>
#include <vector>

using namespace Win32Bridge::Bridge;

namespace
{
    GuestRegistryContext* Registry() { return CurrentGuestRegistryContext(); }
    LSTATUS Status(DWORD error) { return static_cast<LSTATUS>(error); }
    bool IsAdvapiLibrary(const std::wstring& library) { return _wcsicmp(library.c_str(), L"advapi32.dll") == 0; }
    bool IsTextRegistryType(DWORD type) { return type == REG_SZ || type == REG_EXPAND_SZ || type == REG_MULTI_SZ; }

    bool ToWide(LPCSTR value, std::wstring* result)
    {
        if (!result) return false;
        if (!value) { result->clear(); return true; }
        const int length = ::MultiByteToWideChar(BridgeGetACP(), 0, value, -1, nullptr, 0);
        if (length <= 0) return false;
        std::vector<wchar_t> buffer(static_cast<size_t>(length));
        if (::MultiByteToWideChar(BridgeGetACP(), 0, value, -1, buffer.data(), length) != length) return false;
        result->assign(buffer.data());
        return true;
    }
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegOpenKeyExW(HKEY parent, LPCWSTR subKey, DWORD, REGSAM access, PHKEY result)
{
    if (!Registry() || !result) return Status(ERROR_INVALID_PARAMETER);
    DWORD error = 0;
    return Registry()->OpenKey(parent, subKey, access, result, &error) ? ERROR_SUCCESS : Status(error);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegOpenCurrentUser(REGSAM access, PHKEY result)
{
    const auto registry = Registry();
    if (!registry) return ERROR_INVALID_HANDLE;
    if (!result) return ERROR_INVALID_PARAMETER;
    DWORD error = ERROR_SUCCESS;
    return registry->OpenKey(HKEY_CURRENT_USER, nullptr, access, result, &error, true)
        ? ERROR_SUCCESS : Status(error);
}

HKEY WINAPI Win32Bridge::Bridge::BridgeSHRegDuplicateHKey(HKEY key)
{
    const auto registry = Registry();
    HKEY duplicate = nullptr;
    DWORD error = ERROR_INVALID_HANDLE;
    if (registry && registry->OpenKey(key, nullptr, MAXIMUM_ALLOWED, &duplicate, &error, true))
        return duplicate;
    return nullptr;
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegCreateKeyExW(HKEY parent, LPCWSTR subKey, DWORD, LPWSTR, DWORD, REGSAM access, LPSECURITY_ATTRIBUTES, PHKEY result, LPDWORD disposition)
{
    if (!Registry() || !result) return Status(ERROR_INVALID_PARAMETER);
    DWORD error = 0;
    return Registry()->CreateKey(parent, subKey, access, result, disposition, &error) ? ERROR_SUCCESS : Status(error);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegCreateKeyW(HKEY parent, LPCWSTR subKey, PHKEY result)
{
    return BridgeRegCreateKeyExW(parent, subKey, 0, nullptr, 0,
        MAXIMUM_ALLOWED, nullptr, result, nullptr);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeIsTextUnicode(
    const void* buffer, int byteCount, LPINT tests)
{
    if (!buffer || byteCount < 0)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (byteCount < static_cast<int>(sizeof(wchar_t))) return FALSE;
    const BYTE* bytes = static_cast<const BYTE*>(buffer);
    bool hasZeroHighByte = false;
    bool hasUnicodeBom = byteCount >= 2 && bytes[0] == 0xff && bytes[1] == 0xfe;
    for (int index = 1; index < byteCount; index += 2)
        hasZeroHighByte = hasZeroHighByte || bytes[index] == 0;
    if (tests)
    {
        int result = 0;
        if (hasUnicodeBom) result |= IS_TEXT_UNICODE_SIGNATURE;
        if (hasZeroHighByte) result |= IS_TEXT_UNICODE_STATISTICS;
        *tests &= result;
    }
    return hasUnicodeBom || hasZeroHighByte;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeOpenSCManagerW(LPCWSTR, LPCWSTR, DWORD)
{
    BridgeSetLastError(ERROR_SUCCESS);
    return reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(0x76000001));
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeOpenServiceW(
    HANDLE manager, LPCWSTR serviceName, DWORD)
{
    if (manager != reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(0x76000001)) ||
        !serviceName || !*serviceName)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    // The sandbox has no host SCM services. Report absence rather than exposing
    // or fabricating control over services outside the guest environment.
    BridgeSetLastError(ERROR_SERVICE_DOES_NOT_EXIST);
    return nullptr;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeCloseServiceHandle(HANDLE handle)
{
    if (!handle) { BridgeSetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeQueryServiceConfigW(
    HANDLE, PVOID, DWORD, LPDWORD requiredSize)
{
    if (requiredSize) *requiredSize = 0;
    BridgeSetLastError(ERROR_SERVICE_DOES_NOT_EXIST);
    return FALSE;
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegQueryValueExW(HKEY key, LPCWSTR name, LPDWORD, LPDWORD type, LPBYTE data, LPDWORD byteCount)
{
    if (!Registry()) return Status(ERROR_INVALID_FUNCTION);
    DWORD error = 0;
    return Registry()->QueryValue(key, name, type, data, byteCount, &error) ? ERROR_SUCCESS : Status(error);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegSetValueExW(HKEY key, LPCWSTR name, DWORD, DWORD type, const BYTE* data, DWORD byteCount)
{
    if (!Registry()) return Status(ERROR_INVALID_FUNCTION);
    DWORD error = 0;
    return Registry()->SetValue(key, name, type, data, byteCount, &error) ? ERROR_SUCCESS : Status(error);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegCloseKey(HKEY key)
{
    if (key == HKEY_CURRENT_USER || key == HKEY_LOCAL_MACHINE || key == HKEY_USERS ||
        key == HKEY_CLASSES_ROOT || key == HKEY_CURRENT_CONFIG) return ERROR_SUCCESS;
    if (!Registry()) return Status(ERROR_INVALID_FUNCTION);
    DWORD error = 0;
    return Registry()->CloseKey(key, &error) ? ERROR_SUCCESS : Status(error);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegDeleteValueW(HKEY key, LPCWSTR name)
{
    if (!Registry()) return Status(ERROR_INVALID_FUNCTION);
    DWORD error = 0;
    return Registry()->DeleteValue(key, name, &error) ? ERROR_SUCCESS : Status(error);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegDeleteKeyW(HKEY key, LPCWSTR subKey)
{
    if (!Registry()) return Status(ERROR_INVALID_FUNCTION);
    DWORD error = 0;
    return Registry()->DeleteKey(key, subKey, &error) ? ERROR_SUCCESS : Status(error);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegEnumKeyExW(HKEY key, DWORD index, LPWSTR name, LPDWORD characterCount, LPDWORD, LPWSTR, LPDWORD, PFILETIME)
{
    if (!Registry()) return Status(ERROR_INVALID_FUNCTION);
    DWORD error = 0;
    return Registry()->EnumKey(key, index, name, characterCount, &error) ? ERROR_SUCCESS : Status(error);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegEnumValueW(HKEY key, DWORD index, LPWSTR name,
    LPDWORD characterCount, LPDWORD, LPDWORD type, LPBYTE data, LPDWORD byteCount)
{
    if (!Registry()) return Status(ERROR_INVALID_FUNCTION);
    DWORD error = 0;
    return Registry()->EnumValue(key, index, name, characterCount, type, data, byteCount, &error)
        ? ERROR_SUCCESS : Status(error);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegQueryInfoKeyW(HKEY key, LPWSTR, LPDWORD, LPDWORD,
    LPDWORD subKeys, LPDWORD maximumSubKeyLength, LPDWORD, LPDWORD values,
    LPDWORD maximumValueNameLength, LPDWORD maximumValueDataLength, LPDWORD,
    PFILETIME lastWriteTime)
{
    if (!Registry()) return Status(ERROR_INVALID_FUNCTION);
    DWORD error = 0;
    return Registry()->QueryInfoKey(key, subKeys, maximumSubKeyLength, values,
        maximumValueNameLength, maximumValueDataLength, lastWriteTime, &error)
        ? ERROR_SUCCESS : Status(error);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegNotifyChangeKeyValue(
    HKEY key, BOOL subtree, DWORD flags, HANDLE event, BOOL asynchronous)
{
    constexpr DWORD ThreadAgnostic = 0x10000000u;
    constexpr DWORD Changes = REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_ATTRIBUTES |
        REG_NOTIFY_CHANGE_LAST_SET | REG_NOTIFY_CHANGE_SECURITY;
    if ((flags & ~(Changes | ThreadAgnostic)) ||
        ((flags & ThreadAgnostic) && !asynchronous) || (asynchronous && !event))
        return ERROR_INVALID_PARAMETER;
    const auto registry = Registry();
    const auto kernel = CurrentGuestKernelContext();
    if (!registry || !kernel) return ERROR_INVALID_HANDLE;
    struct SyncEvent
    {
        GuestKernelContext& kernel;
        HANDLE handle = nullptr;
        ~SyncEvent() { if (handle) kernel.CloseHandle(handle, nullptr); }
    } local{*kernel};

    try
    {
        DWORD error = ERROR_SUCCESS;
        if (!asynchronous)
        {
            local.handle = kernel->CreateEvent(true, false, nullptr, &error);
            if (!local.handle) return Status(error);
            event = local.handle;
        }
        GuestKernelContext::IoEvent target;
        if (!kernel->CaptureIoEvent(event, target, &error)) return Status(error);
        ULONGLONG registration = 0;
        const DWORD thread = flags & ThreadAgnostic ? 0 : ::GetCurrentThreadId();
        if (!registry->NotifyChange(key, subtree != FALSE, flags & Changes, target,
            BridgeGetCurrentProcessId(), thread, registration, &error)) return Status(error);
        if (asynchronous) return ERROR_SUCCESS;

        const DWORD waited = kernel->WaitForSingleObject(event, INFINITE, &error);
        registry->CancelNotification(registration);
        return waited == WAIT_OBJECT_0 ? ERROR_SUCCESS : Status(error ? error : ERROR_OPERATION_ABORTED);
    }
    catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegFlushKey(HKEY)
{
    if (!Registry()) return Status(ERROR_INVALID_FUNCTION);
    DWORD error = 0;
    return Registry()->Flush(&error) ? ERROR_SUCCESS : Status(error);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegOpenKeyExA(HKEY parent, LPCSTR subKey, DWORD options, REGSAM access, PHKEY result)
{
    std::wstring wide;
    if (subKey && !ToWide(subKey, &wide)) return Status(ERROR_INVALID_PARAMETER);
    return BridgeRegOpenKeyExW(parent, subKey ? wide.c_str() : nullptr, options, access, result);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegCreateKeyExA(HKEY parent, LPCSTR subKey, DWORD reserved, LPSTR, DWORD options, REGSAM access, LPSECURITY_ATTRIBUTES attributes, PHKEY result, LPDWORD disposition)
{
    std::wstring wide;
    if (!ToWide(subKey, &wide)) return Status(ERROR_INVALID_PARAMETER);
    return BridgeRegCreateKeyExW(parent, wide.c_str(), reserved, nullptr, options, access, attributes, result, disposition);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegQueryValueExA(HKEY key, LPCSTR name, LPDWORD reserved, LPDWORD type, LPBYTE data, LPDWORD byteCount)
{
    if (!byteCount) return Status(ERROR_INVALID_PARAMETER);
    std::wstring wideName;
    if (name && !ToWide(name, &wideName)) return Status(ERROR_INVALID_PARAMETER);

    DWORD registryType = 0;
    DWORD wideByteCount = 0;
    const LSTATUS probe = BridgeRegQueryValueExW(key, name ? wideName.c_str() : nullptr, reserved, &registryType, nullptr, &wideByteCount);
    if (probe != ERROR_SUCCESS) return probe;
    if (type) *type = registryType;
    if (!IsTextRegistryType(registryType))
        return BridgeRegQueryValueExW(key, name ? wideName.c_str() : nullptr, reserved, type, data, byteCount);

    std::vector<BYTE> wideBytes(wideByteCount);
    DWORD readBytes = wideByteCount;
    const LSTATUS read = BridgeRegQueryValueExW(key, name ? wideName.c_str() : nullptr, reserved, type, wideBytes.data(), &readBytes);
    if (read != ERROR_SUCCESS) return read;
    const int characterCount = static_cast<int>(readBytes / sizeof(wchar_t));
    const int required = ::WideCharToMultiByte(BridgeGetACP(), 0, reinterpret_cast<LPCWCH>(wideBytes.data()), characterCount, nullptr, 0, nullptr, nullptr);
    if (required < 0) return Status(ERROR_INVALID_DATA);
    if (!data) { *byteCount = static_cast<DWORD>(required); return ERROR_SUCCESS; }
    if (*byteCount < static_cast<DWORD>(required)) { *byteCount = static_cast<DWORD>(required); return Status(ERROR_MORE_DATA); }
    if (::WideCharToMultiByte(BridgeGetACP(), 0, reinterpret_cast<LPCWCH>(wideBytes.data()), characterCount, reinterpret_cast<LPSTR>(data), required, nullptr, nullptr) != required)
        return Status(ERROR_INVALID_DATA);
    *byteCount = static_cast<DWORD>(required);
    return ERROR_SUCCESS;
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegSetValueExA(HKEY key, LPCSTR name, DWORD reserved, DWORD type, const BYTE* data, DWORD byteCount)
{
    std::wstring wideName;
    if (name && !ToWide(name, &wideName)) return Status(ERROR_INVALID_PARAMETER);
    if (!IsTextRegistryType(type) || byteCount == 0)
        return BridgeRegSetValueExW(key, name ? wideName.c_str() : nullptr, reserved, type, data, byteCount);
    if (!data) return Status(ERROR_INVALID_PARAMETER);

    const int characters = ::MultiByteToWideChar(BridgeGetACP(), 0, reinterpret_cast<LPCCH>(data), static_cast<int>(byteCount), nullptr, 0);
    if (characters <= 0) return Status(ERROR_INVALID_DATA);
    std::vector<wchar_t> wide(static_cast<size_t>(characters));
    if (::MultiByteToWideChar(BridgeGetACP(), 0, reinterpret_cast<LPCCH>(data), static_cast<int>(byteCount), wide.data(), characters) != characters)
        return Status(ERROR_INVALID_DATA);
    return BridgeRegSetValueExW(key, name ? wideName.c_str() : nullptr, reserved, type,
        reinterpret_cast<const BYTE*>(wide.data()), static_cast<DWORD>(wide.size() * sizeof(wchar_t)));
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegDeleteValueA(HKEY key, LPCSTR name)
{
    std::wstring wide;
    return ToWide(name, &wide) ? BridgeRegDeleteValueW(key, wide.c_str()) : Status(ERROR_INVALID_PARAMETER);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegDeleteKeyA(HKEY key, LPCSTR subKey)
{
    std::wstring wide;
    return ToWide(subKey, &wide) ? BridgeRegDeleteKeyW(key, wide.c_str()) : Status(ERROR_INVALID_PARAMETER);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegDeleteTreeW(HKEY key, LPCWSTR subKey)
{
    const auto registry = Registry();
    if (!registry) return ERROR_INVALID_HANDLE;
    try
    {
        DWORD error = ERROR_SUCCESS;
        registry->DeleteTree(key, subKey, &error);
        return Status(error);
    }
    catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegDeleteTreeA(HKEY key, LPCSTR subKey)
{
    try
    {
        std::wstring wide;
        return ToWide(subKey, &wide) ? BridgeRegDeleteTreeW(key, wide.c_str()) : ERROR_INVALID_PARAMETER;
    }
    catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
}

namespace
{
    LSTATUS WINAPI BridgeRegCopyTreeW(HKEY source, LPCWSTR subKey, HKEY destination)
    {
        const auto registry = Registry();
        if (!registry) return ERROR_INVALID_HANDLE;
        try
        {
            DWORD error = ERROR_SUCCESS;
            registry->CopyTree(source, subKey, destination, &error);
            return Status(error);
        }
        catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
    }

    LSTATUS WINAPI BridgeRegCopyTreeA(HKEY source, LPCSTR subKey, HKEY destination)
    {
        try
        {
            std::wstring wide;
            if (!ToWide(subKey, &wide)) return ERROR_INVALID_PARAMETER;
            return BridgeRegCopyTreeW(source, subKey ? wide.c_str() : nullptr, destination);
        }
        catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
    }

    LSTATUS WINAPI BridgeRegRenameKey(HKEY key, LPCWSTR subKey, LPCWSTR newName)
    {
        const auto registry = Registry();
        if (!registry) return ERROR_INVALID_HANDLE;
        try
        {
            DWORD error = ERROR_SUCCESS;
            registry->RenameKey(key, subKey, newName, &error);
            return Status(error);
        }
        catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
    }

    LSTATUS WINAPI BridgeRegEnumKeyW(HKEY key, DWORD index, LPWSTR name, DWORD characters)
    {
        if (!name || !characters) return ERROR_INVALID_PARAMETER;
        return BridgeRegEnumKeyExW(key, index, name, &characters, nullptr, nullptr, nullptr, nullptr);
    }

    LSTATUS WINAPI BridgeRegEnumKeyA(HKEY key, DWORD index, LPSTR name, DWORD characters)
    {
        if (!name || !characters) return ERROR_INVALID_PARAMETER;
        return BridgeRegEnumKeyExA(key, index, name, &characters, nullptr, nullptr, nullptr, nullptr);
    }
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegEnumKeyExA(HKEY key, DWORD index, LPSTR name,
    LPDWORD characters, LPDWORD reserved, LPSTR keyClass, LPDWORD classLength, PFILETIME written)
{
    if (!name || !characters || reserved || (keyClass && !classLength)) return ERROR_INVALID_PARAMETER;
    try
    {
        DWORD length = 0;
        const LSTATUS probe = BridgeRegEnumKeyExW(key, index, nullptr, &length, nullptr, nullptr, nullptr, nullptr);
        if (probe != ERROR_MORE_DATA) return probe;
        std::vector<wchar_t> wide(static_cast<size_t>(length) + 1);
        ++length;
        const auto status = BridgeRegEnumKeyExW(key, index, wide.data(), &length, nullptr, nullptr, nullptr, nullptr);
        if (status) return status;
        const UINT codePage = BridgeGetACP();
        const int required = ::WideCharToMultiByte(codePage, 0, wide.data(), -1, nullptr, 0, nullptr, nullptr);
        if (!required) return Status(::GetLastError());
        if (*characters < static_cast<DWORD>(required)) return ERROR_MORE_DATA;
        if (keyClass && !*classLength) return ERROR_MORE_DATA;
        if (!::WideCharToMultiByte(codePage, 0, wide.data(), -1, name, required, nullptr, nullptr))
            return Status(::GetLastError());
        *characters = static_cast<DWORD>(required - 1);
        if (keyClass) *keyClass = 0;
        if (classLength) *classLength = 0;
        if (written) *written = {};
        return ERROR_SUCCESS;
    }
    catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegEnumValueA(HKEY key, DWORD index, LPSTR name,
    LPDWORD characterCount, LPDWORD reserved, LPDWORD type, LPBYTE data, LPDWORD byteCount)
{
    if (!characterCount) return Status(ERROR_INVALID_PARAMETER);
    const DWORD suppliedNameCharacters = *characterCount;
    const DWORD suppliedDataBytes = byteCount ? *byteCount : 0;
    DWORD wideCharacters = 0;
    DWORD registryType = 0;
    DWORD wideDataBytes = 0;
    LSTATUS status = BridgeRegEnumValueW(key, index, nullptr, &wideCharacters, reserved,
        &registryType, nullptr, &wideDataBytes);
    if (status != ERROR_MORE_DATA && status != ERROR_SUCCESS) return status;
    std::vector<wchar_t> wideName(static_cast<size_t>(wideCharacters) + 1);
    DWORD capacity = wideCharacters + 1;
    std::vector<BYTE> wideData(IsTextRegistryType(registryType) ? wideDataBytes : 0);
    DWORD readDataBytes = wideDataBytes;
    status = BridgeRegEnumValueW(key, index, wideName.data(), &capacity, reserved,
        &registryType, IsTextRegistryType(registryType) ? wideData.data() : data,
        IsTextRegistryType(registryType) ? &readDataBytes : byteCount);
    if (status != ERROR_SUCCESS) return status;
    if (type) *type = registryType;
    const int required = ::WideCharToMultiByte(BridgeGetACP(), 0, wideName.data(), static_cast<int>(capacity),
        nullptr, 0, nullptr, nullptr);
    if (required < 0) return Status(ERROR_INVALID_DATA);
    DWORD requiredDataBytes = wideDataBytes;
    if (IsTextRegistryType(registryType))
    {
        requiredDataBytes = static_cast<DWORD>(::WideCharToMultiByte(BridgeGetACP(), 0,
            reinterpret_cast<LPCWCH>(wideData.data()), static_cast<int>(readDataBytes / sizeof(wchar_t)),
            nullptr, 0, nullptr, nullptr));
    }
    if (byteCount) *byteCount = requiredDataBytes;
    if (!name || suppliedNameCharacters <= static_cast<DWORD>(required) ||
        (data && (!byteCount || suppliedDataBytes < requiredDataBytes)))
    {
        *characterCount = static_cast<DWORD>(required);
        return Status(ERROR_MORE_DATA);
    }
    ::WideCharToMultiByte(BridgeGetACP(), 0, wideName.data(), static_cast<int>(capacity),
        name, static_cast<int>(suppliedNameCharacters), nullptr, nullptr);
    name[required] = '\0';
    if (data && IsTextRegistryType(registryType) && requiredDataBytes)
        ::WideCharToMultiByte(BridgeGetACP(), 0, reinterpret_cast<LPCWCH>(wideData.data()),
            static_cast<int>(readDataBytes / sizeof(wchar_t)), reinterpret_cast<LPSTR>(data),
            static_cast<int>(suppliedDataBytes), nullptr, nullptr);
    *characterCount = static_cast<DWORD>(required);
    return ERROR_SUCCESS;
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegQueryInfoKeyA(HKEY key, LPSTR, LPDWORD,
    LPDWORD reserved, LPDWORD subKeys, LPDWORD maximumSubKeyLength, LPDWORD maximumClassLength,
    LPDWORD values, LPDWORD maximumValueNameLength, LPDWORD maximumValueDataLength,
    LPDWORD securityDescriptorLength, PFILETIME lastWriteTime)
{
    return BridgeRegQueryInfoKeyW(key, nullptr, nullptr, reserved, subKeys, maximumSubKeyLength,
        maximumClassLength, values, maximumValueNameLength, maximumValueDataLength,
        securityDescriptorLength, lastWriteTime);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeLookupPrivilegeValueW(LPCWSTR, LPCWSTR name, PLUID value)
{
    if (!name || !value)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    // Privileges are scoped to the guest only.  The deterministic LUID lets
    // callers build TOKEN_PRIVILEGES structures without obtaining a host token.
    value->LowPart = 1;
    value->HighPart = 0;
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeOpenProcessToken(HANDLE process, DWORD, PHANDLE token)
{
    if (!token || !CurrentGuestKernelContext())
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    DWORD error = ERROR_SUCCESS, code = 0;
    if (process != BridgeGetCurrentProcess() && !CurrentGuestKernelContext()->GetExitCode(process, true, &code, &error))
    { BridgeSetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    HANDLE guestToken = CurrentGuestKernelContext()->CreateToken(&error);
    if (!guestToken)
    {
        BridgeSetLastError(error);
        return FALSE;
    }
    *token = guestToken;
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeAdjustTokenPrivileges(HANDLE token, BOOL, PTOKEN_PRIVILEGES, DWORD, PTOKEN_PRIVILEGES, PDWORD)
{
    if (!CurrentGuestKernelContext() || !token)
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetFileSecurityW(LPCWSTR fileName, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR descriptor, DWORD descriptorLength, LPDWORD requiredLength)
{
    if (!fileName || !requiredLength)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const DWORD required = sizeof(SECURITY_DESCRIPTOR);
    *requiredLength = required;
    if (!descriptor || descriptorLength < required)
    {
        BridgeSetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    ZeroMemory(descriptor, required);
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetFileSecurityW(LPCWSTR fileName, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR)
{
    if (!fileName)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    // ACLs cannot escape the LocalFolder sandbox.  A successful no-op matches
    // the effective guest model: every guest file is owned by this app.
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegDeleteKeyExW(HKEY key, LPCWSTR subKey, REGSAM view, DWORD reserved)
{
    if (reserved || (view != 0 && view != KEY_WOW64_32KEY && view != KEY_WOW64_64KEY))
        return ERROR_INVALID_PARAMETER;
    return BridgeRegDeleteKeyW(key, subKey);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetUserNameW(LPWSTR buffer, LPDWORD characters)
{
    static const wchar_t user[] = L"Win32Bridge";
    const DWORD required = static_cast<DWORD>(_countof(user));
    if (!characters) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!buffer || *characters < required) { *characters = required; BridgeSetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(buffer, user, required * sizeof(wchar_t));
    *characters = required - 1;
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeLookupAccountNameW(LPCWSTR, LPCWSTR, PSID, LPDWORD sidSize, LPWSTR, LPDWORD domainSize, PSID_NAME_USE)
{
    if (sidSize) *sidSize = 0;
    if (domainSize) *domainSize = 0;
    BridgeSetLastError(ERROR_NONE_MAPPED);
    return FALSE;
}

LONG WINAPI Win32Bridge::Bridge::BridgeLsaOpenPolicy(PVOID, PVOID, ACCESS_MASK, PVOID policy)
{
    if (policy) *reinterpret_cast<ULONG_PTR*>(policy) = 1;
    return 0;
}
LONG WINAPI Win32Bridge::Bridge::BridgeLsaAddAccountRights(ULONG_PTR, PSID, PVOID, ULONG) { return 0; }
LONG WINAPI Win32Bridge::Bridge::BridgeLsaClose(ULONG_PTR) { return 0; }

BOOLEAN WINAPI Win32Bridge::Bridge::BridgeSystemFunction036(PVOID buffer, ULONG length)
{
    if (!buffer && length != 0) return FALSE;
    // Guest-local entropy is used only for compatibility identifiers; it is
    // never represented as host credentials or security material.
    static std::atomic<ULONGLONG> state{ 0x9e3779b97f4a7c15ull };
    ULONGLONG value = state.fetch_add(0x9e3779b97f4a7c15ull);
    BYTE* output = static_cast<BYTE*>(buffer);
    for (ULONG index = 0; index < length; ++index)
    {
        value ^= value << 13;
        value ^= value >> 7;
        value ^= value << 17;
        output[index] = static_cast<BYTE>(value >> 24);
    }
    return TRUE;
}

namespace
{
    DWORD RegistryTypeFlag(DWORD type)
    {
        switch (type)
        {
        case REG_NONE: return RRF_RT_REG_NONE;
        case REG_SZ: return RRF_RT_REG_SZ;
        case REG_EXPAND_SZ: return RRF_RT_REG_EXPAND_SZ;
        case REG_BINARY: return RRF_RT_REG_BINARY;
        case REG_DWORD: return RRF_RT_REG_DWORD;
        case REG_MULTI_SZ: return RRF_RT_REG_MULTI_SZ;
        case REG_QWORD: return RRF_RT_REG_QWORD;
        default: return 0;
        }
    }

    class RegistryKey final
    {
    public:
        explicit RegistryKey(HKEY root) : m_root(root), key(root) {}
        ~RegistryKey() { if (key != m_root) BridgeRegCloseKey(key); }
        LSTATUS Open(LPCWSTR subKey, REGSAM access)
        {
            return subKey && *subKey ? BridgeRegOpenKeyExW(m_root, subKey, 0, access, &key) : ERROR_SUCCESS;
        }
    private:
        HKEY m_root;
    public:
        HKEY key;
    };

    LSTATUS ReadRegistryValue(HKEY key, LPCWSTR subKey, LPCWSTR name, DWORD flags,
        bool ansi, DWORD& type, std::vector<BYTE>& data)
    {
        constexpr DWORD Views = RRF_SUBKEY_WOW6464KEY | RRF_SUBKEY_WOW6432KEY;
        constexpr DWORD Valid = RRF_RT_ANY | RRF_NOEXPAND | RRF_ZEROONFAILURE | Views;
        const DWORD restriction = flags & RRF_RT_ANY;
        if ((flags & ~Valid) || (subKey && *subKey && (flags & Views) == Views) ||
            ((restriction & RRF_RT_REG_EXPAND_SZ) && restriction != RRF_RT_ANY && !(flags & RRF_NOEXPAND)))
            return ERROR_INVALID_PARAMETER;
        const auto registry = Registry();
        if (!registry) return ERROR_INVALID_HANDLE;
        RegistryKey selected(key);
        const LSTATUS opened = selected.Open(subKey, KEY_QUERY_VALUE);
        if (opened) return opened;

        DWORD error = ERROR_SUCCESS;
        if (!registry->ReadValue(selected.key, name, type, data, &error)) return Status(error);
        if (IsTextRegistryType(type))
        {
            if (data.size() % sizeof(wchar_t)) return ERROR_INVALID_DATA;
            std::wstring text(data.size() / sizeof(wchar_t), L'\0');
            if (!data.empty()) memcpy(&text[0], data.data(), data.size());
            const size_t terminators = type == REG_MULTI_SZ ? 2 : 1;
            size_t existing = 0;
            while (existing < terminators && existing < text.size() && text[text.size() - existing - 1] == 0)
                ++existing;
            text.append(terminators - existing, L'\0');
            if (type == REG_EXPAND_SZ && !(flags & RRF_NOEXPAND))
            {
                const auto loader = CurrentGuestModuleLoader();
                if (!loader) return ERROR_INVALID_FUNCTION;
                text = loader->Environment().Expand(text.c_str());
                text.push_back(L'\0');
                type = REG_SZ;
            }
            if (text.size() > INT_MAX / sizeof(wchar_t)) return ERROR_NOT_ENOUGH_MEMORY;
            if (ansi)
            {
                const int count = static_cast<int>(text.size());
                const UINT codePage = BridgeGetACP();
                const int required = ::WideCharToMultiByte(codePage, 0, text.data(), count, nullptr, 0, nullptr, nullptr);
                if (!required) return Status(::GetLastError());
                data.resize(required);
                if (::WideCharToMultiByte(codePage, 0, text.data(), count,
                    reinterpret_cast<LPSTR>(data.data()), required, nullptr, nullptr) != required)
                    return Status(::GetLastError());
            }
            else
            {
                data.resize(text.size() * sizeof(wchar_t));
                memcpy(data.data(), text.data(), data.size());
            }
        }
        if (restriction && restriction != RRF_RT_ANY && !(restriction & RegistryTypeFlag(type)))
            return ERROR_UNSUPPORTED_TYPE;
        if (type == REG_BINARY &&
            ((restriction == RRF_RT_DWORD && data.size() != sizeof(DWORD)) ||
             (restriction == RRF_RT_QWORD && data.size() != sizeof(ULONGLONG))))
            return ERROR_DATATYPE_MISMATCH;
        return ERROR_SUCCESS;
    }

    LSTATUS GetRegistryValue(HKEY key, LPCWSTR subKey, LPCWSTR name, DWORD flags,
        bool ansi, LPDWORD type, PVOID buffer, LPDWORD bytes)
    {
        if (buffer && !bytes) return ERROR_INVALID_PARAMETER;
        const DWORD capacity = buffer ? *bytes : 0;
        DWORD actualType = MAXDWORD;
        LSTATUS status;
        try
        {
            std::vector<BYTE> data;
            status = ReadRegistryValue(key, subKey, name, flags, ansi, actualType, data);
            if (actualType != MAXDWORD)
            {
                if (type) *type = actualType;
                if (bytes) *bytes = static_cast<DWORD>(data.size());
            }
            if (!status && buffer)
            {
                if (capacity < data.size()) status = ERROR_MORE_DATA;
                else if (!data.empty()) memcpy(buffer, data.data(), data.size());
            }
        }
        catch (const std::bad_alloc&) { status = ERROR_NOT_ENOUGH_MEMORY; }
        if (status && buffer && (flags & RRF_ZEROONFAILURE)) memset(buffer, 0, capacity);
        return status;
    }
    template<typename Char, auto Create, auto Set>
    LSTATUS SetSubKeyValue(HKEY key, const Char* subKey, const Char* value,
        DWORD type, const void* data, DWORD bytes)
    {
        try
        {
            RegistryKey selected(key);
            if (subKey && *subKey)
            {
                const LSTATUS status = Create(key, subKey, 0, nullptr,
                    REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &selected.key, nullptr);
                if (status) return status;
            }
            return Set(selected.key, value, 0, type, static_cast<const BYTE*>(data), bytes);
        }
        catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
    }

    template<typename Char, auto Open, auto Delete>
    LSTATUS DeleteSubKeyValue(HKEY key, const Char* subKey, const Char* value)
    {
        try
        {
            RegistryKey selected(key);
            if (subKey && *subKey)
            {
                const LSTATUS status = Open(key, subKey, 0, KEY_SET_VALUE, &selected.key);
                if (status) return status;
            }
            return Delete(selected.key, value);
        }
        catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
    }
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegGetValueW(HKEY key, LPCWSTR subKey, LPCWSTR value,
    DWORD flags, LPDWORD type, PVOID data, LPDWORD bytes)
{
    return GetRegistryValue(key, subKey, value, flags, false, type, data, bytes);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegGetValueA(HKEY key, LPCSTR subKey, LPCSTR value,
    DWORD flags, LPDWORD type, PVOID data, LPDWORD bytes)
{
    LSTATUS error = ERROR_INVALID_PARAMETER;
    try
    {
        std::wstring wideKey, wideValue;
        if (ToWide(subKey, &wideKey) && ToWide(value, &wideValue))
            return GetRegistryValue(key, wideKey.c_str(), wideValue.c_str(), flags, true, type, data, bytes);
    }
    catch (const std::bad_alloc&) { error = ERROR_NOT_ENOUGH_MEMORY; }
    if (data && bytes && (flags & RRF_ZEROONFAILURE)) memset(data, 0, *bytes);
    return error;
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegSetKeyValueA(HKEY key, LPCSTR subKey, LPCSTR value,
    DWORD type, const void* data, DWORD bytes)
{
    return SetSubKeyValue<char, BridgeRegCreateKeyExA, BridgeRegSetValueExA>(key, subKey, value, type, data, bytes);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegSetKeyValueW(HKEY key, LPCWSTR subKey, LPCWSTR value,
    DWORD type, const void* data, DWORD bytes)
{
    return SetSubKeyValue<wchar_t, BridgeRegCreateKeyExW, BridgeRegSetValueExW>(key, subKey, value, type, data, bytes);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegDeleteKeyValueA(HKEY key, LPCSTR subKey, LPCSTR value)
{
    return DeleteSubKeyValue<char, BridgeRegOpenKeyExA, BridgeRegDeleteValueA>(key, subKey, value);
}

LSTATUS WINAPI Win32Bridge::Bridge::BridgeRegDeleteKeyValueW(HKEY key, LPCWSTR subKey, LPCWSTR value)
{
    return DeleteSubKeyValue<wchar_t, BridgeRegOpenKeyExW, BridgeRegDeleteValueW>(key, subKey, value);
}

BOOL WINAPI BridgeAllocateAndInitializeSid(PSID_IDENTIFIER_AUTHORITY authority,
    BYTE count, DWORD s0, DWORD s1, DWORD s2, DWORD s3, DWORD s4, DWORD s5,
    DWORD s6, DWORD s7, PSID* result)
{
    if (!authority || !result || count > 8) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const size_t bytes = 8 + static_cast<size_t>(count) * sizeof(DWORD);
    BYTE* memory = static_cast<BYTE*>(malloc(bytes));
    if (!memory) { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    memory[0] = SID_REVISION; memory[1] = count;
    memcpy(memory + 2, authority->Value, 6);
    const DWORD values[8] = { s0, s1, s2, s3, s4, s5, s6, s7 };
    memcpy(memory + 8, values, static_cast<size_t>(count) * sizeof(DWORD));
    *result = memory;
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

PVOID WINAPI BridgeFreeSid(PSID sid) { free(sid); return nullptr; }

PUCHAR WINAPI BridgeGetSidSubAuthorityCount(PSID sid)
{
    return sid ? reinterpret_cast<PUCHAR>(sid) + 1 : nullptr;
}

PDWORD WINAPI BridgeGetSidSubAuthority(PSID sid, DWORD index)
{
    if (!sid || index >= *(reinterpret_cast<PUCHAR>(sid) + 1)) return nullptr;
    return reinterpret_cast<PDWORD>(reinterpret_cast<BYTE*>(sid) + 8) + index;
}

BOOL WINAPI BridgeCheckTokenMembership(HANDLE, PSID sid, PBOOL member)
{
    if (!sid || !member) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    // The sandboxed guest has ordinary user membership, never host
    // administrator authority. World and authenticated-user checks succeed.
    *member = TRUE;
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetTokenInformation(HANDLE token, TOKEN_INFORMATION_CLASS informationClass,
    LPVOID information, DWORD length, PDWORD required)
{
    if (!required) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!CurrentGuestKernelContext() || !CurrentGuestKernelContext()->IsToken(token)) { BridgeSetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (informationClass == TokenUser || informationClass == TokenOwner)
    {
        struct VirtualSid { BYTE revision, count, authority[6]; DWORD sub[5]; };
        static const VirtualSid sid{1,5,{0,0,0,0,0,5},{21,0,0,0,1000}};
        const DWORD header = informationClass == TokenUser ? sizeof(TOKEN_USER) : sizeof(TOKEN_OWNER);
        *required = header + sizeof(sid);
        if (!information || length < *required) { BridgeSetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        auto embedded = static_cast<BYTE*>(information) + header;
        memcpy(embedded,&sid,sizeof(sid));
        if (informationClass == TokenUser) { auto user=static_cast<TOKEN_USER*>(information); user->User.Sid=embedded; user->User.Attributes=0; }
        else static_cast<TOKEN_OWNER*>(information)->Owner=embedded;
        BridgeSetLastError(0); return TRUE;
    }
    if (informationClass == TokenType || informationClass == TokenSessionId)
    {
        *required=sizeof(DWORD);if(!information||length<*required){BridgeSetLastError(ERROR_INSUFFICIENT_BUFFER);return FALSE;}
        *static_cast<DWORD*>(information)=informationClass==TokenType?static_cast<DWORD>(TokenPrimary):0;BridgeSetLastError(0);return TRUE;
    }
    if (informationClass == TokenPrivileges)
    {
        *required=sizeof(DWORD);if(!information||length<*required){BridgeSetLastError(ERROR_INSUFFICIENT_BUFFER);return FALSE;}
        *static_cast<DWORD*>(information)=0;BridgeSetLastError(0);return TRUE;
    }
    if (informationClass == TokenElevation)
    {
        *required = sizeof(TOKEN_ELEVATION);
        if (!information || length < *required) { BridgeSetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        static_cast<TOKEN_ELEVATION*>(information)->TokenIsElevated = FALSE;
        return TRUE;
    }
    if (informationClass == TokenElevationType)
    {
        *required = sizeof(TOKEN_ELEVATION_TYPE);
        if (!information || length < *required) { BridgeSetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        *static_cast<TOKEN_ELEVATION_TYPE*>(information) = TokenElevationTypeDefault;
        return TRUE;
    }
    BridgeSetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

namespace
{
    template<typename Entry, typename Char>
    LSTATUS QueryMultipleRegistryValues(HKEY key, Entry* entries, DWORD count, Char* buffer, DWORD* bytes)
    {
        if (!entries || !count || !bytes || (!buffer && *bytes)) return ERROR_INVALID_PARAMETER;
        constexpr size_t TransferLimit = 1024u * 1024u;
        if (count > TransferLimit / sizeof(Entry)) return ERROR_MORE_DATA;
        const size_t available = TransferLimit - count * sizeof(Entry);
        const auto registry = Registry();
        if (!registry) return ERROR_INVALID_HANDLE;
        try
        {
            std::vector<std::wstring> names(count);
            for (DWORD index = 0; index < count; ++index)
            {
                const auto name = entries[index].ve_valuename;
                if constexpr (std::is_same_v<Char, char>)
                {
                    if (!ToWide(name, &names[index])) return ERROR_INVALID_PARAMETER;
                }
                else if (name) names[index] = name;
            }
            std::vector<GuestRegistryContext::ValueData> values;
            DWORD error = ERROR_SUCCESS;
            constexpr bool Ansi = std::is_same_v<Char, char>;
            if (!registry->ReadValues(key, names, Ansi ? 2 * available : available, values, &error))
                return Status(error);

            size_t required = 0;
            const UINT codePage = Ansi ? BridgeGetACP() : 0;
            for (auto& value : values)
            {
                if (Ansi && IsTextRegistryType(value.type) && !value.bytes.empty())
                {
                    if (value.bytes.size() % sizeof(wchar_t)) return ERROR_INVALID_DATA;
                    const auto text = reinterpret_cast<LPCWCH>(value.bytes.data());
                    const int length = static_cast<int>(value.bytes.size() / sizeof(wchar_t));
                    const int size = ::WideCharToMultiByte(codePage, 0, text, length, nullptr, 0, nullptr, nullptr);
                    if (!size) return Status(::GetLastError());
                    std::vector<BYTE> converted(static_cast<size_t>(size));
                    if (::WideCharToMultiByte(codePage, 0, text, length,
                        reinterpret_cast<LPSTR>(converted.data()), size, nullptr, nullptr) != size)
                        return Status(::GetLastError());
                    value.bytes.swap(converted);
                }
                required += value.bytes.size();
                if (required > available) return ERROR_MORE_DATA;
            }

            const DWORD capacity = *bytes;
            *bytes = static_cast<DWORD>(required);
            if (!buffer || capacity < required) return ERROR_MORE_DATA;
            auto* position = reinterpret_cast<BYTE*>(buffer);
            for (DWORD index = 0; index < count; ++index)
            {
                const auto& value = values[index];
                entries[index].ve_type = value.type;
                entries[index].ve_valuelen = static_cast<DWORD>(value.bytes.size());
                entries[index].ve_valueptr = reinterpret_cast<DWORD_PTR>(position);
                if (!value.bytes.empty()) memcpy(position, value.bytes.data(), value.bytes.size());
                position += value.bytes.size();
            }
            return ERROR_SUCCESS;
        }
        catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
    }

    LSTATUS WINAPI BridgeRegQueryMultipleValuesA(HKEY key, PVALENTA entries, DWORD count, LPSTR buffer, DWORD* bytes)
    {
        return QueryMultipleRegistryValues(key, entries, count, buffer, bytes);
    }

    LSTATUS WINAPI BridgeRegQueryMultipleValuesW(HKEY key, PVALENTW entries, DWORD count, LPWSTR buffer, DWORD* bytes)
    {
        return QueryMultipleRegistryValues(key, entries, count, buffer, bytes);
    }

    LSTATUS WINAPI BridgeRegDeleteKeyExA(HKEY key, LPCSTR subKey, REGSAM view, DWORD reserved)
    {
        if (!subKey) return ERROR_INVALID_PARAMETER;
        try
        {
            std::wstring wide;
            return ToWide(subKey, &wide) ? BridgeRegDeleteKeyExW(key, wide.c_str(), view, reserved)
                                         : ERROR_INVALID_PARAMETER;
        }
        catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
    }

    LSTATUS WINAPI BridgeRegOpenKeyA(HKEY key, LPCSTR subKey, PHKEY result)
    {
        try { return BridgeRegOpenKeyExA(key, subKey, 0, MAXIMUM_ALLOWED, result); }
        catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
    }

    LSTATUS WINAPI BridgeRegOpenKeyW(HKEY key, LPCWSTR subKey, PHKEY result)
    {
        try { return BridgeRegOpenKeyExW(key, subKey, 0, MAXIMUM_ALLOWED, result); }
        catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
    }

    LSTATUS WINAPI BridgeRegCreateKeyA(HKEY key, LPCSTR subKey, PHKEY result)
    {
        try
        {
            return BridgeRegCreateKeyExA(key, subKey, 0, nullptr, 0,
                MAXIMUM_ALLOWED, nullptr, result, nullptr);
        }
        catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
    }

    template<typename Char, LSTATUS (WINAPI* Open)(HKEY, const Char*, PHKEY),
        LSTATUS (WINAPI* Query)(HKEY, const Char*, LPDWORD, LPDWORD, LPBYTE, LPDWORD)>
    LSTATUS QueryLegacyDefaultValue(HKEY key, const Char* subKey, Char* data, LONG* bytes)
    {
        if ((!bytes && data) || (data && *bytes < 0)) return ERROR_INVALID_PARAMETER;
        DWORD size = data ? static_cast<DWORD>(*bytes) : 0;
        HKEY opened = nullptr;
        try
        {
            if (subKey && *subKey)
            {
                const auto error = Open(key, subKey, &opened);
                if (error) return error;
            }
            LSTATUS error = Query(opened ? opened : key, nullptr, nullptr, nullptr,
                reinterpret_cast<LPBYTE>(data), &size);
            if (opened) BridgeRegCloseKey(opened);
            if (error == ERROR_FILE_NOT_FOUND)
            {
                size = sizeof(Char);
                error = data && *bytes < static_cast<LONG>(size) ? ERROR_MORE_DATA : ERROR_SUCCESS;
                if (!error && data) *data = 0;
            }
            if (!error || error == ERROR_MORE_DATA)
            {
                if (size > static_cast<DWORD>(LONG_MAX)) return ERROR_MORE_DATA;
                if (bytes) *bytes = static_cast<LONG>(size);
            }
            return error;
        }
        catch (const std::bad_alloc&)
        {
            if (opened) BridgeRegCloseKey(opened);
            return ERROR_NOT_ENOUGH_MEMORY;
        }
    }

    LSTATUS WINAPI BridgeRegQueryValueA(HKEY key, LPCSTR subKey, LPSTR data, LONG* bytes)
    {
        return QueryLegacyDefaultValue<char, BridgeRegOpenKeyA, BridgeRegQueryValueExA>(key, subKey, data, bytes);
    }

    LSTATUS WINAPI BridgeRegQueryValueW(HKEY key, LPCWSTR subKey, LPWSTR data, LONG* bytes)
    {
        return QueryLegacyDefaultValue<wchar_t, BridgeRegOpenKeyW, BridgeRegQueryValueExW>(key, subKey, data, bytes);
    }

    template<typename Char, LSTATUS (WINAPI* Set)(HKEY, const Char*, const Char*, DWORD, const void*, DWORD)>
    LSTATUS SetLegacyDefaultValue(HKEY key, const Char* subKey, DWORD type, const Char* data)
    {
        if (type != REG_SZ || !data) return ERROR_INVALID_PARAMETER;
        const size_t length = std::char_traits<Char>::length(data);
        if (length >= MAXDWORD / sizeof(Char)) return ERROR_INVALID_PARAMETER;
        return Set(key, subKey, nullptr, REG_SZ, data, static_cast<DWORD>((length + 1) * sizeof(Char)));
    }

    LSTATUS WINAPI BridgeRegSetValueA(HKEY key, LPCSTR subKey, DWORD type, LPCSTR data, DWORD)
    {
        return SetLegacyDefaultValue<char, BridgeRegSetKeyValueA>(key, subKey, type, data);
    }

    LSTATUS WINAPI BridgeRegSetValueW(HKEY key, LPCWSTR subKey, DWORD type, LPCWSTR data, DWORD)
    {
        return SetLegacyDefaultValue<wchar_t, BridgeRegSetKeyValueW>(key, subKey, type, data);
    }
}

ImportResolution Win32Bridge::Bridge::ResolveAdvapi32Import(const ImportedSymbol& symbol)
{
    auto resolution = CompatibilityCatalog::Resolve(symbol);
    if (symbol.importedByOrdinal) return resolution;
    const bool advapi = IsAdvapiLibrary(symbol.library);
    if (!advapi && (_wcsnicmp(symbol.name.c_str(), L"reg", 3) != 0 ||
        (_wcsicmp(symbol.library.c_str(), L"kernel32.dll") != 0 &&
         _wcsicmp(symbol.library.c_str(), L"kernelbase.dll") != 0))) return resolution;

    // The NT 6.1 KERNEL32 exports and later KERNELBASE forwarders use the same guest registry.
    static const struct { LPCWSTR name; ULONGLONG address; } kernelRegistryExports[] =
    {
        {L"RegCloseKey", reinterpret_cast<ULONGLONG>(&BridgeRegCloseKey)},
        {L"RegCreateKeyExA", reinterpret_cast<ULONGLONG>(&BridgeRegCreateKeyExA)},
        {L"RegCreateKeyExW", reinterpret_cast<ULONGLONG>(&BridgeRegCreateKeyExW)},
        {L"RegDeleteKeyExA", reinterpret_cast<ULONGLONG>(&BridgeRegDeleteKeyExA)},
        {L"RegDeleteKeyExW", reinterpret_cast<ULONGLONG>(&BridgeRegDeleteKeyExW)},
        {L"RegDeleteTreeA", reinterpret_cast<ULONGLONG>(&BridgeRegDeleteTreeA)},
        {L"RegDeleteTreeW", reinterpret_cast<ULONGLONG>(&BridgeRegDeleteTreeW)},
        {L"RegDeleteValueA", reinterpret_cast<ULONGLONG>(&BridgeRegDeleteValueA)},
        {L"RegDeleteValueW", reinterpret_cast<ULONGLONG>(&BridgeRegDeleteValueW)},
        {L"RegEnumKeyExA", reinterpret_cast<ULONGLONG>(&BridgeRegEnumKeyExA)},
        {L"RegEnumKeyExW", reinterpret_cast<ULONGLONG>(&BridgeRegEnumKeyExW)},
        {L"RegEnumValueA", reinterpret_cast<ULONGLONG>(&BridgeRegEnumValueA)},
        {L"RegEnumValueW", reinterpret_cast<ULONGLONG>(&BridgeRegEnumValueW)},
        {L"RegFlushKey", reinterpret_cast<ULONGLONG>(&BridgeRegFlushKey)},
        {L"RegGetValueA", reinterpret_cast<ULONGLONG>(&BridgeRegGetValueA)},
        {L"RegGetValueW", reinterpret_cast<ULONGLONG>(&BridgeRegGetValueW)},
        {L"RegNotifyChangeKeyValue", reinterpret_cast<ULONGLONG>(&BridgeRegNotifyChangeKeyValue)},
        {L"RegOpenCurrentUser", reinterpret_cast<ULONGLONG>(&BridgeRegOpenCurrentUser)},
        {L"RegOpenKeyExA", reinterpret_cast<ULONGLONG>(&BridgeRegOpenKeyExA)},
        {L"RegOpenKeyExW", reinterpret_cast<ULONGLONG>(&BridgeRegOpenKeyExW)},
        {L"RegQueryInfoKeyA", reinterpret_cast<ULONGLONG>(&BridgeRegQueryInfoKeyA)},
        {L"RegQueryInfoKeyW", reinterpret_cast<ULONGLONG>(&BridgeRegQueryInfoKeyW)},
        {L"RegQueryValueExA", reinterpret_cast<ULONGLONG>(&BridgeRegQueryValueExA)},
        {L"RegQueryValueExW", reinterpret_cast<ULONGLONG>(&BridgeRegQueryValueExW)},
        {L"RegSetValueExA", reinterpret_cast<ULONGLONG>(&BridgeRegSetValueExA)},
        {L"RegSetValueExW", reinterpret_cast<ULONGLONG>(&BridgeRegSetValueExW)},
    };
    for (const auto& entry : kernelRegistryExports)
    {
        if (_wcsicmp(symbol.name.c_str(), entry.name) != 0) continue;
        resolution.disposition = ImportDisposition::NeedsBridge;
        resolution.targetAddress = entry.address;
        resolution.note = L"Persistent guest registry adapter; host registry is not exposed.";
        return resolution;
    }
    if (advapi)
    {
        if (_wcsicmp(symbol.name.c_str(), L"regcreatekeyw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegCreateKeyW);
        else if (_wcsicmp(symbol.name.c_str(), L"regdeletekeyw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegDeleteKeyW);
        else if (_wcsicmp(symbol.name.c_str(), L"regcopytreea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegCopyTreeA);
        else if (_wcsicmp(symbol.name.c_str(), L"regcopytreew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegCopyTreeW);
        else if (_wcsicmp(symbol.name.c_str(), L"regrenamekey") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegRenameKey);
        else if (_wcsicmp(symbol.name.c_str(), L"regenumkeya") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegEnumKeyA);
        else if (_wcsicmp(symbol.name.c_str(), L"regenumkeyw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegEnumKeyW);
        else if (_wcsicmp(symbol.name.c_str(), L"regsetkeyvaluea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegSetKeyValueA);
        else if (_wcsicmp(symbol.name.c_str(), L"regsetkeyvaluew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegSetKeyValueW);
        else if (_wcsicmp(symbol.name.c_str(), L"regdeletekeyvaluea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegDeleteKeyValueA);
        else if (_wcsicmp(symbol.name.c_str(), L"regdeletekeyvaluew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegDeleteKeyValueW);
        else if (_wcsicmp(symbol.name.c_str(), L"regdeletekeya") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegDeleteKeyA);
        else if (_wcsicmp(symbol.name.c_str(), L"lookupprivilegevaluew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLookupPrivilegeValueW);
        else if (_wcsicmp(symbol.name.c_str(), L"openprocesstoken") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOpenProcessToken);
        else if (_wcsicmp(symbol.name.c_str(), L"adjusttokenprivileges") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAdjustTokenPrivileges);
        else if (_wcsicmp(symbol.name.c_str(), L"getfilesecurityw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFileSecurityW);
        else if (_wcsicmp(symbol.name.c_str(), L"setfilesecurityw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetFileSecurityW);
        else if (_wcsicmp(symbol.name.c_str(), L"getusernamew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetUserNameW);
        else if (_wcsicmp(symbol.name.c_str(), L"lookupaccountnamew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLookupAccountNameW);
        else if (_wcsicmp(symbol.name.c_str(), L"lsaopenpolicy") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLsaOpenPolicy);
        else if (_wcsicmp(symbol.name.c_str(), L"lsaaddaccountrights") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLsaAddAccountRights);
        else if (_wcsicmp(symbol.name.c_str(), L"lsaclose") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLsaClose);
        else if (_wcsicmp(symbol.name.c_str(), L"systemfunction036") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSystemFunction036);
        else if (_wcsicmp(symbol.name.c_str(), L"istextunicode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsTextUnicode);
        else if (_wcsicmp(symbol.name.c_str(), L"enumdynamictimezoneinformation") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumDynamicTimeZoneInformation);
        else if (_wcsicmp(symbol.name.c_str(), L"getdynamictimezoneinformationeffectiveyears") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDynamicTimeZoneInformationEffectiveYears);
        else if (_wcsicmp(symbol.name.c_str(), L"allocateandinitializesid") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAllocateAndInitializeSid);
        else if (_wcsicmp(symbol.name.c_str(), L"freesid") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFreeSid);
        else if (_wcsicmp(symbol.name.c_str(), L"getsidsubauthoritycount") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSidSubAuthorityCount);
        else if (_wcsicmp(symbol.name.c_str(), L"getsidsubauthority") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSidSubAuthority);
        else if (_wcsicmp(symbol.name.c_str(), L"checktokenmembership") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCheckTokenMembership);
        else if (_wcsicmp(symbol.name.c_str(), L"gettokeninformation") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTokenInformation);
        else if (_wcsicmp(symbol.name.c_str(), L"openscmanagerw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOpenSCManagerW);
        else if (_wcsicmp(symbol.name.c_str(), L"openservicew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOpenServiceW);
        else if (_wcsicmp(symbol.name.c_str(), L"closeservicehandle") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCloseServiceHandle);
        else if (_wcsicmp(symbol.name.c_str(), L"queryserviceconfigw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeQueryServiceConfigW);
        else if (_wcsicmp(symbol.name.c_str(), L"regcreatekeya") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegCreateKeyA);
        else if (_wcsicmp(symbol.name.c_str(), L"regopenkeya") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegOpenKeyA);
        else if (_wcsicmp(symbol.name.c_str(), L"regopenkeyw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegOpenKeyW);
        else if (_wcsicmp(symbol.name.c_str(), L"regqueryvaluea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegQueryValueA);
        else if (_wcsicmp(symbol.name.c_str(), L"regqueryvaluew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegQueryValueW);
        else if (_wcsicmp(symbol.name.c_str(), L"regquerymultiplevaluesa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegQueryMultipleValuesA);
        else if (_wcsicmp(symbol.name.c_str(), L"regquerymultiplevaluesw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegQueryMultipleValuesW);
        else if (_wcsicmp(symbol.name.c_str(), L"regsetvaluea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegSetValueA);
        else if (_wcsicmp(symbol.name.c_str(), L"regsetvaluew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegSetValueW);
    }

    if (resolution.targetAddress)
    {
        resolution.disposition = ImportDisposition::NeedsBridge;
        if (symbol.name.size() >= 3 &&
            _wcsnicmp(symbol.name.c_str(), L"reg", 3) == 0)
            resolution.note = L"Persistent guest registry adapter; host registry is not exposed.";
        else
            resolution.note = L"Sandboxed ADVAPI security/token compatibility adapter.";
    }
    return resolution;
}
