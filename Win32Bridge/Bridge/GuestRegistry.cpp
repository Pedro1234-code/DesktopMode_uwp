#include "pch.h"
#include "Bridge/GuestRegistry.h"
#include "Bridge/GuestStorage.h"
#include "Bridge/RuntimeDiagnostics.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cwctype>
#include <iterator>
#include <set>

using namespace Win32Bridge::Bridge;

namespace
{
    thread_local GuestRegistryContext* g_registry = nullptr;
    std::atomic<ULONG_PTR> g_nextRegistryHandle{0x50000000};
    constexpr BYTE Magic[8] = { 'W','B','R','H','I','V','E','1' };
    constexpr DWORD FormatVersion = 1;
    constexpr DWORD MaxHiveBytes = 64u * 1024u * 1024u;
    constexpr DWORD MaxKeys = 100000;
    constexpr DWORD MaxNameChars = 32767;
    constexpr DWORD MaxValues = 65536;

    const std::array<GuestRegistryContext::Hive, 6> Hives = {{
        { L"hklm\\system", L"C:\\Windows\\System32\\config\\SYSTEM" },
        { L"hklm\\software", L"C:\\Windows\\System32\\config\\SOFTWARE" },
        { L"hklm\\sam", L"C:\\Windows\\System32\\config\\SAM" },
        { L"hklm\\security", L"C:\\Windows\\System32\\config\\SECURITY" },
        { L"hku\\.default", L"C:\\Windows\\System32\\config\\DEFAULT" },
        { L"hkcu", L"C:\\Users\\Default\\NTUSER.DAT" }
    }};

    void SetError(DWORD* output, DWORD value) { if (output) *output = value; }

    template<typename T> void Append(std::vector<BYTE>* output, T value)
    {
        const BYTE* bytes = reinterpret_cast<const BYTE*>(&value);
        output->insert(output->end(), bytes, bytes + sizeof(value));
    }
    void AppendString(std::vector<BYTE>* output, const std::wstring& value)
    {
        Append<DWORD>(output, static_cast<DWORD>(value.size()));
        const BYTE* bytes = reinterpret_cast<const BYTE*>(value.data());
        output->insert(output->end(), bytes, bytes + value.size() * sizeof(wchar_t));
    }

    class Reader final
    {
    public:
        explicit Reader(const std::vector<BYTE>& bytes) : m_bytes(bytes) {}
        bool Bytes(void* output, size_t count)
        {
            if (m_offset > m_bytes.size() || count > m_bytes.size() - m_offset) return false;
            if (count) memcpy(output, m_bytes.data() + m_offset, count);
            m_offset += count;
            return true;
        }
        template<typename T> bool Scalar(T* output) { return output && Bytes(output, sizeof(T)); }
        bool String(std::wstring* output)
        {
            DWORD count = 0;
            if (!output || !Scalar(&count) || count > MaxNameChars) return false;
            const size_t bytes = static_cast<size_t>(count) * sizeof(wchar_t);
            if (m_offset > m_bytes.size() || bytes > m_bytes.size() - m_offset) return false;
            output->assign(reinterpret_cast<const wchar_t*>(m_bytes.data() + m_offset), count);
            m_offset += bytes;
            return true;
        }
        bool End() const { return m_offset == m_bytes.size(); }
    private:
        const std::vector<BYTE>& m_bytes;
        size_t m_offset = 0;
    };

    bool HasAccess(REGSAM granted, REGSAM required)
    {
        return granted == KEY_ALL_ACCESS || (granted & MAXIMUM_ALLOWED) || (granted & required) == required;
    }
    bool IsPredefined(HKEY key)
    {
        return key == HKEY_CURRENT_USER || key == HKEY_LOCAL_MACHINE || key == HKEY_USERS ||
            key == HKEY_CLASSES_ROOT || key == HKEY_CURRENT_CONFIG;
    }
}

struct GuestRegistryContext::SharedState
{
    std::shared_ptr<GuestStorageContext> storage;
    std::mutex lock;
    KeyTable keys;
    std::unordered_map<ULONG_PTR, Handle> handles;
    std::vector<Notification> notifications;
    ULONGLONG nextNotification = 1;
    bool initialized = false;
};

std::shared_ptr<GuestRegistryContext::SharedState> GuestRegistryContext::AcquireSharedState(
    const std::shared_ptr<GuestStorageContext>& storage)
{
    const auto root = storage ? storage->LocalFolder() : nullptr;
    if (!root) return std::make_shared<SharedState>();
    const void* identity = storage->FileNamespaceIdentity();
    static std::mutex poolLock;
    static std::unordered_map<const void*, std::weak_ptr<SharedState>> pool;
    std::lock_guard<std::mutex> guard(poolLock);
    const auto found = pool.find(identity);
    if (found != pool.end())
        if (const auto live = found->second.lock()) return live;
    for (auto it = pool.begin(); it != pool.end();)
    {
        if (it->second.expired()) it = pool.erase(it);
        else ++it;
    }
    auto state = std::make_shared<SharedState>();
    // Hive files always resolve in the shared LocalFolder, independent of
    // any lower overlay or removable storage mounted by an executable.
    state->storage = std::make_shared<GuestStorageContext>(root, std::wstring{});
    pool.emplace(identity, state);
    return state;
}

GuestRegistryContext::GuestRegistryContext(const std::shared_ptr<GuestStorageContext>& storage)
    : m_shared(AcquireSharedState(storage))
{
}

std::wstring GuestRegistryContext::Normalize(LPCWSTR source)
{
    std::wstring value = source ? source : L"";
    for (auto& character : value)
    {
        if (character == L'/') character = L'\\';
        character = static_cast<wchar_t>(towlower(character));
    }
    return value;
}

std::wstring GuestRegistryContext::NormalizePath(const std::wstring& source, bool preserveCase)
{
    std::wstring result;
    bool separator = true;
    for (wchar_t character : source)
    {
        if (character == L'/' || character == L'\\')
        {
            if (!separator) result.push_back(L'\\');
            separator = true;
        }
        else
        {
            result.push_back(preserveCase ? character : static_cast<wchar_t>(towlower(character)));
            separator = false;
        }
    }
    if (!result.empty() && result.back() == L'\\') result.pop_back();
    return result;
}

std::wstring GuestRegistryContext::CanonicalizeAlias(const std::wstring& source)
{
    const std::wstring path = NormalizePath(source);
    const std::wstring alias = L"hku\\win32bridge";
    if (path == alias) return L"hkcu";
    if (path.size() > alias.size() && path.compare(0, alias.size(), alias) == 0 && path[alias.size()] == L'\\')
        return L"hkcu" + path.substr(alias.size());
    return path;
}

bool GuestRegistryContext::IsPathOrChild(std::wstring_view path, std::wstring_view root)
{
    return path == root || (path.size() > root.size() && path.compare(0, root.size(), root) == 0 && path[root.size()] == L'\\');
}

const GuestRegistryContext::Hive* GuestRegistryContext::HiveForPath(const std::wstring& path) const
{
    for (const auto& hive : Hives) if (IsPathOrChild(path, hive.root)) return &hive;
    return nullptr;
}

bool GuestRegistryContext::ResolveLocked(HKEY key, std::wstring* path, REGSAM* access, DWORD* error) const
{
    if (!path) { SetError(error, ERROR_INVALID_PARAMETER); return false; }
    if (key == HKEY_CURRENT_USER) *path = L"hkcu";
    else if (key == HKEY_LOCAL_MACHINE) *path = L"hklm";
    else if (key == HKEY_USERS) *path = L"hku";
    else if (key == HKEY_CLASSES_ROOT) *path = L"hklm\\software\\classes";
    else if (key == HKEY_CURRENT_CONFIG) *path = L"hklm\\system\\currentcontrolset\\hardware profiles\\current";
    else
    {
        const auto found = m_shared->handles.find(reinterpret_cast<ULONG_PTR>(key));
        if (found == m_shared->handles.end() || found->second.owner != this)
        { SetError(error, ERROR_INVALID_HANDLE); return false; }
        if (found->second.deleted) { SetError(error, ERROR_KEY_DELETED); return false; }
        *path = found->second.path;
        if (access) *access = found->second.access;
        return true;
    }
    if (access) *access = KEY_ALL_ACCESS;
    return true;
}

bool GuestRegistryContext::ComposePathLocked(HKEY parent, LPCWSTR subKey, std::wstring* path,
    std::wstring* displayPath, REGSAM* parentAccess, DWORD* error) const
{
    std::wstring base;
    if (!path || !ResolveLocked(parent, &base, parentAccess, error)) return false;
    std::wstring child = subKey ? subKey : L"";
    while (!child.empty() && (child.front() == L'\\' || child.front() == L'/')) child.erase(child.begin());
    while (!child.empty() && (child.back() == L'\\' || child.back() == L'/')) child.pop_back();
    for (auto& character : child) if (character == L'/') character = L'\\';
    *path = CanonicalizeAlias(child.empty() ? base : base + L"\\" + child);
    if (displayPath)
    {
        const auto key = m_shared->keys.find(base);
        const auto& existing = key != m_shared->keys.end() && NormalizePath(key->second.displayPath) == base
            ? key->second.displayPath : base;
        *displayPath = NormalizePath(child.empty() ? existing : existing + L"\\" + child, true);
        constexpr std::wstring_view alias = L"hku\\win32bridge";
        if (base == L"hku" && IsPathOrChild(*path, L"hkcu"))
            displayPath->replace(0, alias.size(), L"hkcu");
    }
    return true;
}

void GuestRegistryContext::EnsureKeyHierarchyLocked(const std::wstring& path, const std::wstring& displayPath)
{
    size_t offset = 0;
    for (;;)
    {
        const size_t separator = path.find(L'\\', offset);
        const size_t length = separator == std::wstring::npos ? path.size() : separator;
        const std::wstring partial = path.substr(0, length);
        Key& key = m_shared->keys[partial];
        key.path = partial;
        if (key.displayPath.empty()) key.displayPath = displayPath.size() >= length ? displayPath.substr(0, length) : partial;
        if (separator == std::wstring::npos) break;
        offset = separator + 1;
    }
}

void GuestRegistryContext::SeedDefaultsLocked()
{
    for (const wchar_t* path : { L"hklm", L"hku", L"hkcu", L"hklm\\system", L"hklm\\software",
        L"hklm\\sam", L"hklm\\security", L"hku\\.default" }) EnsureKeyHierarchyLocked(path, path);
    EnsureKeyHierarchyLocked(L"hkcu\\software\\classes", L"HKCU\\Software\\Classes");
    EnsureKeyHierarchyLocked(L"hklm\\software\\classes", L"HKLM\\Software\\Classes");
    const wchar_t* environment = L"hklm\\system\\currentcontrolset\\control\\session manager\\environment";
    EnsureKeyHierarchyLocked(environment, L"HKLM\\SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment");
    EnsureKeyHierarchyLocked(L"hklm\\system\\currentcontrolset\\hardware profiles\\current",
        L"HKLM\\SYSTEM\\CurrentControlSet\\Hardware Profiles\\Current");
    if (!m_shared->keys[environment].values.count(L"systemroot"))
    {
        Value value; value.name = L"SystemRoot"; value.type = REG_SZ;
        const wchar_t text[] = L"C:\\Windows";
        const BYTE* first = reinterpret_cast<const BYTE*>(text);
        value.data.assign(first, first + sizeof(text));
        m_shared->keys[environment].values.emplace(L"systemroot", std::move(value));
    }
}

bool GuestRegistryContext::LoadHiveLocked(const Hive& hive, bool* existed, DWORD* error)
{
    if (existed) *existed = false;
    std::vector<BYTE> bytes;
    DWORD storageError = 0;
    if (!m_shared->storage || !m_shared->storage->ReadAllBytes(hive.file, &bytes, &storageError))
    {
        if (storageError == ERROR_FILE_NOT_FOUND || storageError == ERROR_PATH_NOT_FOUND) { SetError(error, 0); return true; }
        SetError(error, storageError); return false;
    }
    if (existed) *existed = true;
    if (bytes.size() < sizeof(Magic) + sizeof(DWORD) * 2 || bytes.size() > MaxHiveBytes)
    { SetError(error, ERROR_BAD_FORMAT); return false; }
    Reader reader(bytes); BYTE magic[sizeof(Magic)] = {}; DWORD version = 0, keyCount = 0;
    if (!reader.Bytes(magic, sizeof(magic)) || memcmp(magic, Magic, sizeof(magic)) ||
        !reader.Scalar(&version) || version != FormatVersion || !reader.Scalar(&keyCount) || keyCount > MaxKeys)
    { SetError(error, ERROR_BAD_FORMAT); return false; }

    std::unordered_map<std::wstring, Key> loaded;
    for (DWORD keyIndex = 0; keyIndex < keyCount; ++keyIndex)
    {
        std::wstring relative, displayRelative; DWORD valueCount = 0;
        if (!reader.String(&relative) || !reader.String(&displayRelative) || !reader.Scalar(&valueCount) || valueCount > MaxValues)
        { SetError(error, ERROR_BAD_FORMAT); return false; }
        const std::wstring path = relative.empty() ? hive.root : std::wstring(hive.root) + L"\\" + NormalizePath(relative);
        if (!IsPathOrChild(path, hive.root)) { SetError(error, ERROR_BAD_FORMAT); return false; }
        Key key; key.path = path;
        key.displayPath = displayRelative.empty() ? path : std::wstring(hive.root) + L"\\" + displayRelative;
        for (DWORD valueIndex = 0; valueIndex < valueCount; ++valueIndex)
        {
            Value value; DWORD dataBytes = 0;
            if (!reader.String(&value.name) || !reader.Scalar(&value.type) || !reader.Scalar(&dataBytes) || dataBytes > MaximumValueBytes)
            { SetError(error, ERROR_BAD_FORMAT); return false; }
            value.data.resize(dataBytes);
            if (!reader.Bytes(value.data.data(), dataBytes)) { SetError(error, ERROR_BAD_FORMAT); return false; }
            key.values[Normalize(value.name.c_str())] = std::move(value);
        }
        loaded[path] = std::move(key);
    }
    if (!reader.End()) { SetError(error, ERROR_BAD_FORMAT); return false; }
    for (auto& entry : loaded) m_shared->keys[entry.first] = std::move(entry.second);
    SetError(error, 0); return true;
}

bool GuestRegistryContext::SaveHiveLocked(const Hive& hive, DWORD* error) const
{
    std::vector<const Key*> keys;
    for (const auto& entry : m_shared->keys) if (IsPathOrChild(entry.first, hive.root)) keys.push_back(&entry.second);
    if (keys.size() > MaxKeys) { SetError(error, ERROR_FILE_TOO_LARGE); return false; }
    std::sort(keys.begin(), keys.end(), [](const Key* a, const Key* b) { return a->path < b->path; });
    std::vector<BYTE> bytes(std::begin(Magic), std::end(Magic));
    Append<DWORD>(&bytes, FormatVersion); Append<DWORD>(&bytes, static_cast<DWORD>(keys.size()));
    const size_t rootLength = wcslen(hive.root);
    for (const Key* key : keys)
    {
        if (key->values.size() > MaxValues) { SetError(error, ERROR_FILE_TOO_LARGE); return false; }
        AppendString(&bytes, key->path == hive.root ? L"" : key->path.substr(rootLength + 1));
        AppendString(&bytes, key->displayPath.size() > rootLength ? key->displayPath.substr(rootLength + 1) : L"");
        std::vector<const Value*> values;
        for (const auto& entry : key->values) values.push_back(&entry.second);
        std::sort(values.begin(), values.end(), [](const Value* a, const Value* b) { return _wcsicmp(a->name.c_str(), b->name.c_str()) < 0; });
        Append<DWORD>(&bytes, static_cast<DWORD>(values.size()));
        for (const Value* value : values)
        {
            AppendString(&bytes, value->name); Append<DWORD>(&bytes, value->type);
            Append<DWORD>(&bytes, static_cast<DWORD>(value->data.size()));
            bytes.insert(bytes.end(), value->data.begin(), value->data.end());
        }
    }
    if (bytes.size() > MaxHiveBytes) { SetError(error, ERROR_FILE_TOO_LARGE); return false; }
    const std::wstring temporary = std::wstring(hive.file) + L".wbrtmp";
    HANDLE file = INVALID_HANDLE_VALUE; DWORD storageError = 0;
    if (!m_shared->storage->CreateFile(temporary.c_str(), GENERIC_WRITE, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
        nullptr, &file, &storageError)) { SetError(error, storageError); return false; }
    DWORD written = 0;
    const bool wrote = m_shared->storage->WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, &storageError) && written == bytes.size();
    const bool flushed = wrote && m_shared->storage->FlushFile(file, &storageError);
    DWORD ignored = 0; m_shared->storage->CloseFile(file, &ignored);
    if (!wrote || !flushed)
    {
        m_shared->storage->DeleteGuestFile(temporary.c_str(), &ignored);
        SetError(error, storageError ? storageError : ERROR_WRITE_FAULT); return false;
    }
    if (!m_shared->storage->MoveGuestPath(temporary.c_str(), hive.file, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH, &storageError))
    {
        m_shared->storage->DeleteGuestFile(temporary.c_str(), &ignored); SetError(error, storageError); return false;
    }
    SetError(error, 0); return true;
}

bool GuestRegistryContext::SavePathLocked(const std::wstring& path, DWORD* error) const
{
    const Hive* hive = HiveForPath(path);
    if (!hive) { SetError(error, 0); return true; }
    return SaveHiveLocked(*hive, error);
}
bool GuestRegistryContext::SaveAllLocked(DWORD* error) const
{
    for (const auto& hive : Hives) if (!SaveHiveLocked(hive, error)) return false;
    SetError(error, 0); return true;
}

bool GuestRegistryContext::EnsureInitializedLocked(DWORD* error)
{
    if (m_shared->initialized) { SetError(error, 0); return true; }
    if (!m_shared->storage) { SetError(error, ERROR_INVALID_FUNCTION); return false; }
    m_shared->keys.clear(); bool missing = false;
    for (const auto& hive : Hives)
    {
        bool existed = false;
        if (!LoadHiveLocked(hive, &existed, error))
        {
            RuntimeDiagnostics::Record(L"REGISTRY: could not load logical hive " + std::wstring(hive.file) + L".");
            m_shared->keys.clear(); return false;
        }
        missing = missing || !existed;
    }
    SeedDefaultsLocked(); m_shared->initialized = true;
    if (missing && !SaveAllLocked(error)) { m_shared->initialized = false; return false; }
    RuntimeDiagnostics::Record(L"REGISTRY: persistent logical hives loaded.");
    SetError(error, 0); return true;
}
bool GuestRegistryContext::Initialize(DWORD* error) { std::lock_guard<std::mutex> guard(m_shared->lock); return EnsureInitializedLocked(error); }

bool GuestRegistryContext::OpenKey(HKEY parent, LPCWSTR subKey, REGSAM access,
    HKEY* result, DWORD* error, bool allocatePredefined)
{
    if (access & SYNCHRONIZE) { SetError(error, ERROR_ACCESS_DENIED); return false; }
    std::lock_guard<std::mutex> guard(m_shared->lock);
    if (!result || !EnsureInitializedLocked(error)) return false;
    std::wstring path; REGSAM parentAccess = 0;
    if (!ComposePathLocked(parent, subKey, &path, nullptr, &parentAccess, error)) return false;
    if (!subKey || !*subKey)
    {
        if (IsPredefined(parent) && !allocatePredefined)
        {
            *result = parent;
            SetError(error, ERROR_SUCCESS);
            return true;
        }
        if (!access || (access & MAXIMUM_ALLOWED)) access = parentAccess;
        if (!HasAccess(parentAccess, access & ~(KEY_WOW64_64KEY | KEY_WOW64_32KEY)))
        { SetError(error, ERROR_ACCESS_DENIED); return false; }
    }
    else if (!IsPredefined(parent) && !HasAccess(parentAccess, KEY_ENUMERATE_SUB_KEYS))
    { SetError(error, ERROR_ACCESS_DENIED); return false; }
    if (!m_shared->keys.count(path)) { SetError(error, ERROR_FILE_NOT_FOUND); return false; }
    const ULONG_PTR token = g_nextRegistryHandle.fetch_add(1, std::memory_order_relaxed);
    m_shared->handles.emplace(token, Handle{this, std::move(path), access ? access : KEY_READ});
    *result = reinterpret_cast<HKEY>(token);
    SetError(error, 0); return true;
}

template<typename Matches>
void GuestRegistryContext::SignalNotificationsLocked(Matches matches, NotificationResult result)
{
    m_shared->notifications.erase(std::remove_if(m_shared->notifications.begin(), m_shared->notifications.end(),
        [&](const Notification& item)
        {
            if (!matches(item)) return false;
            if (result != NotificationResult::OwnerExiting && item.completion)
                item.completion(result);
            item.event.Set(true);
            return true;
        }), m_shared->notifications.end());
}

GuestRegistryContext::~GuestRegistryContext()
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    SignalNotificationsLocked([&](const Notification& item) { return item.owner == this; },
        NotificationResult::OwnerExiting);
    for (auto it = m_shared->handles.begin(); it != m_shared->handles.end();)
    {
        if (it->second.owner == this) it = m_shared->handles.erase(it);
        else ++it;
    }
}

void GuestRegistryContext::PublishNotificationLocked(std::wstring_view path, DWORD filter, bool keyRemoved)
{
    const auto matchesChange = [&](std::wstring_view watched, DWORD mask, bool subtree)
    {
        return ((mask & filter) && (watched == path || (subtree && IsPathOrChild(path, watched)))) ||
            (keyRemoved && IsPathOrChild(watched, path));
    };
    if (!keyRemoved)
    {
        for (auto& entry : m_shared->handles)
        {
            auto& handle = entry.second;
            if (handle.notificationConfigured && !handle.deleted &&
                matchesChange(handle.path, handle.notificationFilter, handle.notificationSubtree))
                handle.notificationPending = true;
        }
    }
    SignalNotificationsLocked([&](const Notification& item)
    {
        if (!matchesChange(item.path, item.filter, item.subtree) &&
            (item.secondaryPath.empty() || !matchesChange(item.secondaryPath, item.filter, item.subtree)))
            return false;
        const auto handle = m_shared->handles.find(reinterpret_cast<ULONG_PTR>(item.key));
        if (handle != m_shared->handles.end()) handle->second.notificationPending = false;
        return true;
    }, keyRemoved ? NotificationResult::Cleanup : NotificationResult::Changed);
}

bool GuestRegistryContext::NotifyChange(HKEY key, bool subtree, DWORD filter,
    const GuestKernelContext::IoEvent& event, DWORD process, DWORD thread,
    ULONGLONG& registration, DWORD* error, NotificationCompletion completion, HKEY secondaryKey)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    if (!EnsureInitializedLocked(error)) return false;
    std::wstring path;
    REGSAM access = 0;
    if (!ResolveLocked(key, &path, &access, error)) return false;
    if (!HasAccess(access, KEY_NOTIFY)) { SetError(error, ERROR_ACCESS_DENIED); return false; }
    if (!m_shared->keys.count(path)) { SetError(error, ERROR_FILE_NOT_FOUND); return false; }
    std::wstring secondaryPath;
    if (secondaryKey)
    {
        if (!ResolveLocked(secondaryKey, &secondaryPath, &access, error)) return false;
        if (!HasAccess(access, KEY_NOTIFY)) { SetError(error, ERROR_ACCESS_DENIED); return false; }
        if (!m_shared->keys.count(secondaryPath)) { SetError(error, ERROR_FILE_NOT_FOUND); return false; }
    }

    const auto opened = m_shared->handles.find(reinterpret_cast<ULONG_PTR>(key));
    if (opened != m_shared->handles.end() && opened->second.notificationConfigured)
    {
        filter = opened->second.notificationFilter;
        subtree = opened->second.notificationSubtree;
        if (opened->second.notificationPending)
        {
            opened->second.notificationPending = false;
            registration = 0;
            if (completion) completion(NotificationResult::Changed);
            event.Set(true);
            SetError(error, ERROR_SUCCESS);
            return true;
        }
    }
    registration = m_shared->nextNotification++;
    m_shared->notifications.push_back({this, key, process, thread, std::move(path), filter, subtree,
        registration, event, std::move(completion), std::move(secondaryPath)});
    if (opened != m_shared->handles.end())
    {
        opened->second.notificationFilter = filter;
        opened->second.notificationSubtree = subtree;
        opened->second.notificationConfigured = true;
    }
    event.Set(false);
    if (const auto& onCompletion = m_shared->notifications.back().completion)
        onCompletion(NotificationResult::Pending);
    SetError(error, ERROR_SUCCESS);
    return true;
}

void GuestRegistryContext::CancelNotification(ULONGLONG registration)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    m_shared->notifications.erase(std::remove_if(m_shared->notifications.begin(), m_shared->notifications.end(),
        [&](const Notification& item)
        { return item.owner == this && item.registration == registration; }), m_shared->notifications.end());
}

void GuestRegistryContext::EndNotificationThread(DWORD thread)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    SignalNotificationsLocked([&](const Notification& item) { return item.owner == this && item.thread == thread; },
        NotificationResult::OwnerExiting);
}

void GuestRegistryContext::EndNotificationProcess(DWORD process)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    SignalNotificationsLocked([&](const Notification& item) { return item.owner == this && item.process == process; },
        NotificationResult::OwnerExiting);
}

bool GuestRegistryContext::CreateKey(HKEY parent, LPCWSTR subKey, REGSAM access, HKEY* result,
    DWORD* disposition, DWORD* error, bool requireExistingParent)
{
    if (access & SYNCHRONIZE) { SetError(error, ERROR_ACCESS_DENIED); return false; }
    std::lock_guard<std::mutex> guard(m_shared->lock);
    if (!result || !EnsureInitializedLocked(error)) return false;
    std::wstring path, display; REGSAM parentAccess = 0;
    if (!ComposePathLocked(parent, subKey, &path, &display, &parentAccess, error)) return false;
    if (!IsPredefined(parent) && !HasAccess(parentAccess, KEY_CREATE_SUB_KEY)) { SetError(error, ERROR_ACCESS_DENIED); return false; }
    if (!HiveForPath(path)) { SetError(error, ERROR_ACCESS_DENIED); return false; }
    const bool created = !m_shared->keys.count(path);
    const size_t parentEnd = path.find_last_of(L'\\');
    if (requireExistingParent && created &&
        (parentEnd == std::wstring::npos || !m_shared->keys.count(path.substr(0, parentEnd))))
    { SetError(error, ERROR_PATH_NOT_FOUND); return false; }
    std::vector<std::wstring> createdPaths;
    size_t offset = 0;
    for (;;)
    {
        const size_t separator = path.find(L'\\', offset);
        const size_t length = separator == std::wstring::npos ? path.size() : separator;
        const std::wstring partial = path.substr(0, length);
        if (!m_shared->keys.count(partial)) createdPaths.push_back(partial);
        if (separator == std::wstring::npos) break;
        offset = separator + 1;
    }
    EnsureKeyHierarchyLocked(path, display);
    if (created && !SavePathLocked(path, error))
    {
        for (const auto& createdPath : createdPaths) m_shared->keys.erase(createdPath);
        return false;
    }
    if (disposition) *disposition = created ? REG_CREATED_NEW_KEY : REG_OPENED_EXISTING_KEY;
    const ULONG_PTR token = g_nextRegistryHandle.fetch_add(1, std::memory_order_relaxed);
    m_shared->handles.emplace(token, Handle{this, std::move(path), access ? access : KEY_READ | KEY_WRITE});
    *result = reinterpret_cast<HKEY>(token);
    for (const auto& createdPath : createdPaths)
    {
        const auto separator = createdPath.find_last_of(L'\\');
        if (separator != std::wstring::npos)
            PublishNotificationLocked(std::wstring_view(createdPath).substr(0, separator), REG_NOTIFY_CHANGE_NAME);
    }
    SetError(error, 0); return true;
}

const GuestRegistryContext::Key* GuestRegistryContext::FindValueKeyLocked(HKEY handle, DWORD* error)
{
    if (!EnsureInitializedLocked(error)) return nullptr;
    std::wstring path; REGSAM access = 0;
    if (!ResolveLocked(handle, &path, &access, error)) return nullptr;
    if (!HasAccess(access, KEY_QUERY_VALUE)) { SetError(error, ERROR_ACCESS_DENIED); return nullptr; }
    const auto key = m_shared->keys.find(path);
    if (key == m_shared->keys.end()) { SetError(error, ERROR_FILE_NOT_FOUND); return nullptr; }
    return &key->second;
}

const GuestRegistryContext::Value* GuestRegistryContext::FindValueLocked(HKEY handle, LPCWSTR name, DWORD* error)
{
    const Key* key = FindValueKeyLocked(handle, error);
    if (!key) return nullptr;
    const auto value = key->values.find(Normalize(name));
    if (value == key->values.end()) { SetError(error, ERROR_FILE_NOT_FOUND); return nullptr; }
    return &value->second;
}

bool GuestRegistryContext::ReadValue(HKEY handle, LPCWSTR name, DWORD& type, std::vector<BYTE>& data, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    const Value* value = FindValueLocked(handle, name, error);
    if (!value) return false;
    data = value->data;
    type = value->type;
    SetError(error, ERROR_SUCCESS);
    return true;
}

bool GuestRegistryContext::ReadValues(HKEY handle, const std::vector<std::wstring>& names, size_t maximumBytes,
    std::vector<ValueData>& values, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    const Key* key = FindValueKeyLocked(handle, error);
    if (!key) return false;
    std::vector<const Value*> selected;
    selected.reserve(names.size());
    for (const auto& name : names)
    {
        const auto found = key->values.find(Normalize(name.c_str()));
        if (found == key->values.end()) { SetError(error, ERROR_FILE_NOT_FOUND); return false; }
        if (found->second.data.size() > maximumBytes) { SetError(error, ERROR_MORE_DATA); return false; }
        maximumBytes -= found->second.data.size();
        selected.push_back(&found->second);
    }
    values.clear();
    values.reserve(selected.size());
    for (const auto* value : selected)
        values.push_back({value->type, value->data});
    SetError(error, ERROR_SUCCESS);
    return true;
}

bool GuestRegistryContext::QueryValue(HKEY handle, LPCWSTR name, LPDWORD type, LPBYTE data, LPDWORD bytes, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    if (!bytes) { SetError(error, ERROR_INVALID_PARAMETER); return false; }
    const Value* value = FindValueLocked(handle, name, error);
    if (!value) return false;
    if (type) *type = value->type;
    const DWORD required = static_cast<DWORD>(value->data.size());
    if (!data) { *bytes = required; SetError(error, 0); return true; }
    if (*bytes < required) { *bytes = required; SetError(error, ERROR_MORE_DATA); return false; }
    if (required) memcpy(data, value->data.data(), required);
    *bytes = required; SetError(error, 0); return true;
}

bool GuestRegistryContext::SetValue(HKEY handle, LPCWSTR name, DWORD type, const BYTE* data, DWORD bytes, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    if ((bytes && !data) || bytes > MaximumValueBytes) { SetError(error, ERROR_INVALID_PARAMETER); return false; }
    if (!EnsureInitializedLocked(error)) return false;
    std::wstring path; REGSAM access = 0;
    if (!ResolveLocked(handle, &path, &access, error)) return false;
    if (!HasAccess(access, KEY_SET_VALUE)) { SetError(error, ERROR_ACCESS_DENIED); return false; }
    auto key = m_shared->keys.find(path); if (key == m_shared->keys.end()) { SetError(error, ERROR_FILE_NOT_FOUND); return false; }
    if (!HiveForPath(path)) { SetError(error, ERROR_ACCESS_DENIED); return false; }
    const std::wstring normalizedName = Normalize(name);
    const auto previous = key->second.values.find(normalizedName);
    const bool hadPrevious = previous != key->second.values.end();
    Value previousValue;
    if (hadPrevious) previousValue = previous->second;
    Value value; value.name = name ? name : L""; value.type = type;
    if (bytes) value.data.assign(data, data + bytes);
    const bool changed = !hadPrevious || previousValue.type != value.type || previousValue.data != value.data;
    key->second.values[normalizedName] = std::move(value);
    if (!SavePathLocked(path, error))
    {
        if (hadPrevious) key->second.values[normalizedName] = std::move(previousValue);
        else key->second.values.erase(normalizedName);
        return false;
    }
    if (changed) PublishNotificationLocked(path, REG_NOTIFY_CHANGE_LAST_SET);
    SetError(error, 0); return true;
}

bool GuestRegistryContext::DeleteValue(HKEY handle, LPCWSTR name, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock); if (!EnsureInitializedLocked(error)) return false;
    std::wstring path; REGSAM access = 0; if (!ResolveLocked(handle, &path, &access, error)) return false;
    if (!HasAccess(access, KEY_SET_VALUE)) { SetError(error, ERROR_ACCESS_DENIED); return false; }
    auto key = m_shared->keys.find(path); const std::wstring normalized = Normalize(name);
    if (!HiveForPath(path)) { SetError(error, ERROR_ACCESS_DENIED); return false; }
    if (key == m_shared->keys.end() || !key->second.values.count(normalized)) { SetError(error, ERROR_FILE_NOT_FOUND); return false; }
    Value previous = key->second.values[normalized];
    key->second.values.erase(normalized);
    if (!SavePathLocked(path, error))
    {
        key->second.values[normalized] = std::move(previous);
        return false;
    }
    PublishNotificationLocked(path, REG_NOTIFY_CHANGE_LAST_SET);
    SetError(error, 0); return true;
}

bool GuestRegistryContext::DeleteKey(HKEY parent, LPCWSTR subKey, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock); if (!EnsureInitializedLocked(error)) return false;
    std::wstring path; REGSAM access = 0; if (!ComposePathLocked(parent, subKey, &path, nullptr, &access, error)) return false;
    if (!IsPredefined(parent) && !HasAccess(access, KEY_CREATE_SUB_KEY)) { SetError(error, ERROR_ACCESS_DENIED); return false; }
    return DeleteKeyLocked(path, error);
}

bool GuestRegistryContext::DeleteOpenKey(HKEY key, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    if (!EnsureInitializedLocked(error)) return false;
    std::wstring path;
    REGSAM access = 0;
    if (!ResolveLocked(key, &path, &access, error)) return false;
    if (!HasAccess(access, DELETE)) { SetError(error, ERROR_ACCESS_DENIED); return false; }
    return DeleteKeyLocked(path, error);
}

bool GuestRegistryContext::DeleteKeyLocked(const std::wstring& path, DWORD* error)
{
    const Hive* hive = HiveForPath(path);
    if (!hive || path == hive->root) { SetError(error, ERROR_ACCESS_DENIED); return false; }
    if (!m_shared->keys.count(path)) { SetError(error, ERROR_FILE_NOT_FOUND); return false; }
    for (const auto& entry : m_shared->keys) if (entry.first != path && IsPathOrChild(entry.first, path))
    { SetError(error, ERROR_ACCESS_DENIED); return false; }
    Key previous = m_shared->keys[path];
    m_shared->keys.erase(path);
    if (!SavePathLocked(path, error))
    {
        m_shared->keys[path] = std::move(previous);
        return false;
    }
    for (auto& handle : m_shared->handles)
        if (handle.second.path == path) handle.second.deleted = true;
    PublishNotificationLocked(path, 0, true);
    PublishNotificationLocked(std::wstring_view(path).substr(0, path.find_last_of(L'\\')), REG_NOTIFY_CHANGE_NAME);
    SetError(error, 0); return true;
}

bool GuestRegistryContext::DeleteTree(HKEY parent, LPCWSTR subKey, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    if (!EnsureInitializedLocked(error)) return false;
    std::wstring path;
    REGSAM access = 0;
    if (!ComposePathLocked(parent, subKey, &path, nullptr, &access, error)) return false;
    const bool removeKey = subKey && *subKey;
    const auto hive = HiveForPath(path);
    if (!hive || (removeKey && path == hive->root))
    { SetError(error, ERROR_ACCESS_DENIED); return false; }
    const auto key = m_shared->keys.find(path);
    if (key == m_shared->keys.end()) { SetError(error, ERROR_FILE_NOT_FOUND); return false; }
    const REGSAM required = removeKey ? KEY_CREATE_SUB_KEY
        : DELETE | KEY_QUERY_VALUE | KEY_ENUMERATE_SUB_KEYS | (key->second.values.empty() ? 0 : KEY_SET_VALUE);
    if (!HasAccess(access, required)) { SetError(error, ERROR_ACCESS_DENIED); return false; }

    decltype(m_shared->keys) removed;
    const auto shouldRemove = [&](const std::wstring& candidate)
    { return IsPathOrChild(candidate, path) && (removeKey || candidate != path); };
    const auto count = std::count_if(m_shared->keys.begin(), m_shared->keys.end(),
        [&](const decltype(m_shared->keys)::value_type& entry) { return shouldRemove(entry.first); });
    removed.reserve(static_cast<size_t>(count));
    decltype(key->second.values) previousValues;
    if (!removeKey) previousValues.swap(key->second.values);
    for (auto it = m_shared->keys.begin(); it != m_shared->keys.end();)
    {
        const auto current = it++;
        if (shouldRemove(current->first)) removed.insert(m_shared->keys.extract(current));
    }
    try
    {
        if (!SaveHiveLocked(*hive, error))
        {
            m_shared->keys.merge(removed);
            if (!removeKey) previousValues.swap(m_shared->keys.find(path)->second.values);
            return false;
        }
    }
    catch (...)
    {
        m_shared->keys.merge(removed);
        if (!removeKey) previousValues.swap(m_shared->keys.find(path)->second.values);
        throw;
    }
    for (auto& handle : m_shared->handles)
        if (removed.count(handle.second.path)) handle.second.deleted = true;
    if (removeKey)
    {
        PublishNotificationLocked(path, 0, true);
        PublishNotificationLocked(std::wstring_view(path).substr(0, path.find_last_of(L'\\')), REG_NOTIFY_CHANGE_NAME);
    }
    else
    {
        SignalNotificationsLocked([&](const Notification& item)
        {
            return removed.count(item.path) != 0 || removed.count(item.secondaryPath) != 0;
        }, NotificationResult::Cleanup);
        const DWORD changes = (removed.empty() ? 0 : REG_NOTIFY_CHANGE_NAME) |
            (previousValues.empty() ? 0 : REG_NOTIFY_CHANGE_LAST_SET);
        if (changes) PublishNotificationLocked(path, changes);
    }
    SetError(error, ERROR_SUCCESS);
    return true;
}

bool GuestRegistryContext::CommitTreeLocked(const Hive& hive, KeyTable changes,
    const std::vector<std::wstring>& removals, DWORD* error)
{
    auto& keys = m_shared->keys;
    KeyTable original;
    std::vector<std::wstring> installed;
    installed.reserve(changes.size());
    for (const auto& entry : changes) installed.push_back(entry.first);
    original.reserve(removals.size() + changes.size());
    keys.reserve(keys.size() + changes.size());

    const auto remember = [&](const std::wstring& path)
    {
        auto node = keys.extract(path);
        if (!node.empty()) original.insert(std::move(node));
    };
    for (const auto& path : removals) remember(path);
    for (const auto& path : installed) remember(path);
    keys.merge(changes);
    const auto rollback = [&]()
    {
        for (const auto& path : installed) keys.erase(path);
        keys.merge(original);
    };
    try
    {
        if (SaveHiveLocked(hive, error)) return true;
    }
    catch (...)
    {
        rollback();
        throw;
    }
    rollback();
    return false;
}

bool GuestRegistryContext::CopyTree(HKEY source, LPCWSTR subKey, HKEY destination, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    if (!EnsureInitializedLocked(error)) return false;
    std::wstring from, to;
    REGSAM sourceAccess = 0, destinationAccess = 0;
    if (!ComposePathLocked(source, subKey, &from, nullptr, &sourceAccess, error) ||
        !ResolveLocked(destination, &to, &destinationAccess, error)) return false;
    const auto sourceKey = m_shared->keys.find(from);
    const auto destinationKey = m_shared->keys.find(to);
    if (sourceKey == m_shared->keys.end() || destinationKey == m_shared->keys.end())
    { SetError(error, ERROR_FILE_NOT_FOUND); return false; }
    const auto hive = HiveForPath(to);
    const REGSAM required = KEY_CREATE_SUB_KEY | (sourceKey->second.values.empty() ? 0 : KEY_SET_VALUE);
    if (!hive || !HasAccess(sourceAccess, KEY_READ) || !HasAccess(destinationAccess, required))
    { SetError(error, ERROR_ACCESS_DENIED); return false; }
    if (from == to) { SetError(error, ERROR_SUCCESS); return true; }
    if (IsPathOrChild(to, from)) { SetError(error, ERROR_INVALID_PARAMETER); return false; }

    KeyTable changes;
    std::vector<std::pair<std::wstring, DWORD>> notifications;
    const auto& displayRoot = NormalizePath(destinationKey->second.displayPath) == to
        ? destinationKey->second.displayPath : to;
    for (const auto& entry : m_shared->keys)
    {
        if (!IsPathOrChild(entry.first, from)) continue;
        const std::wstring target = to + entry.first.substr(from.size());
        if (target.size() > MaxNameChars) { SetError(error, ERROR_FILENAME_EXCED_RANGE); return false; }
        const auto current = m_shared->keys.find(target);
        const auto& originalDisplay = NormalizePath(entry.second.displayPath) == entry.first
            ? entry.second.displayPath : entry.first;
        Key copy = current == m_shared->keys.end()
            ? Key{target, displayRoot + originalDisplay.substr(from.size()), {}}
            : current->second;
        for (const auto& value : entry.second.values) copy.values[value.first] = value.second;
        if (current == m_shared->keys.end())
            notifications.emplace_back(target.substr(0, target.find_last_of(L'\\')), REG_NOTIFY_CHANGE_NAME);
        if (!entry.second.values.empty()) notifications.emplace_back(target, REG_NOTIFY_CHANGE_LAST_SET);
        if (current == m_shared->keys.end() || !entry.second.values.empty())
            changes.emplace(target, std::move(copy));
    }
    if (!changes.empty() && !CommitTreeLocked(*hive, std::move(changes), {}, error)) return false;
    for (const auto& change : notifications) PublishNotificationLocked(change.first, change.second);
    SetError(error, ERROR_SUCCESS);
    return true;
}

bool GuestRegistryContext::RenameKey(HKEY key, LPCWSTR subKey, LPCWSTR newName, DWORD* error)
{
    if (!newName || !*newName || wcspbrk(newName, L"\\/"))
    { SetError(error, ERROR_INVALID_PARAMETER); return false; }
    std::lock_guard<std::mutex> guard(m_shared->lock);
    if (!EnsureInitializedLocked(error)) return false;
    std::wstring from;
    REGSAM access = 0;
    if (!ComposePathLocked(key, subKey, &from, nullptr, &access, error)) return false;
    const auto hive = HiveForPath(from);
    if (!hive || from == hive->root || !HasAccess(access, KEY_WRITE))
    { SetError(error, ERROR_ACCESS_DENIED); return false; }
    const auto source = m_shared->keys.find(from);
    if (source == m_shared->keys.end()) { SetError(error, ERROR_FILE_NOT_FOUND); return false; }
    const auto separator = from.find_last_of(L'\\');
    const auto parent = from.substr(0, separator);
    const auto target = from.substr(0, separator + 1) + Normalize(newName);
    if (target != from && m_shared->keys.count(target))
    { SetError(error, ERROR_ALREADY_EXISTS); return false; }
    const auto& sourceDisplay = NormalizePath(source->second.displayPath) == from
        ? source->second.displayPath : from;
    const auto display = sourceDisplay.substr(0, separator + 1) + newName;

    KeyTable changes;
    std::vector<std::wstring> removals;
    for (const auto& entry : m_shared->keys)
    {
        if (!IsPathOrChild(entry.first, from)) continue;
        auto changed = entry.second;
        changed.path = target + entry.first.substr(from.size());
        if (changed.path.size() > MaxNameChars)
        { SetError(error, ERROR_FILENAME_EXCED_RANGE); return false; }
        const auto& originalDisplay = NormalizePath(entry.second.displayPath) == entry.first
            ? entry.second.displayPath : entry.first;
        changed.displayPath = display + originalDisplay.substr(from.size());
        auto path = changed.path;
        changes.emplace(std::move(path), std::move(changed));
        if (target != from) removals.push_back(entry.first);
    }
    std::vector<std::pair<std::wstring*, std::wstring>> renamedReferences;
    if (target != from)
    {
        for (auto& entry : m_shared->handles)
        {
            auto& handle = entry.second;
            if (!handle.deleted && IsPathOrChild(handle.path, from))
                renamedReferences.emplace_back(&handle.path, target + handle.path.substr(from.size()));
        }
        for (auto& notification : m_shared->notifications)
            if (IsPathOrChild(notification.path, from))
                renamedReferences.emplace_back(&notification.path, target + notification.path.substr(from.size()));
    }
    if (!CommitTreeLocked(*hive, std::move(changes), removals, error)) return false;
    for (auto& reference : renamedReferences) reference.first->swap(reference.second);
    PublishNotificationLocked(parent, REG_NOTIFY_CHANGE_NAME);
    SetError(error, ERROR_SUCCESS);
    return true;
}

std::vector<std::pair<std::wstring, const GuestRegistryContext::Key*>> GuestRegistryContext::SubKeysLocked(
    const std::wstring& path) const
{
    std::vector<std::pair<std::wstring, const Key*>> children;
    const std::wstring prefix = path + L"\\";
    for (const auto& entry : m_shared->keys)
    {
        if (entry.first.compare(0, prefix.size(), prefix) ||
            entry.first.size() == prefix.size() ||
            entry.first.find(L'\\', prefix.size()) != std::wstring::npos) continue;
        const auto& display = NormalizePath(entry.second.displayPath) == entry.first
            ? entry.second.displayPath : entry.first;
        const size_t separator = display.find_last_of(L'\\');
        children.emplace_back(separator == std::wstring::npos ? display : display.substr(separator + 1), &entry.second);
    }
    if (path == L"hku")
    {
        const auto currentUser = m_shared->keys.find(L"hkcu");
        if (currentUser != m_shared->keys.end()) children.emplace_back(L"Win32Bridge", &currentUser->second);
    }
    return children;
}

void GuestRegistryContext::FillKeyStatisticsLocked(const Key& key, KeyInfo& info) const
{
    const auto children = SubKeysLocked(key.path);
    info.subKeyCount = static_cast<DWORD>(children.size());
    info.valueCount = static_cast<DWORD>(key.values.size());
    for (const auto& child : children)
        info.maximumSubKeyLength = (std::max)(info.maximumSubKeyLength, static_cast<DWORD>(child.first.size()));
    for (const auto& entry : key.values)
    {
        info.maximumValueNameLength = (std::max)(info.maximumValueNameLength, static_cast<DWORD>(entry.second.name.size()));
        info.maximumValueDataLength = (std::max)(info.maximumValueDataLength, static_cast<DWORD>(entry.second.data.size()));
    }
}

bool GuestRegistryContext::ReadKeyInfo(HKEY handle, bool fullName, bool statistics, KeyInfo& result, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    if (!EnsureInitializedLocked(error)) return false;
    std::wstring path;
    REGSAM access = 0;
    if (!ResolveLocked(handle, &path, &access, error)) return false;
    if (!fullName && !HasAccess(access, KEY_QUERY_VALUE))
    { SetError(error, ERROR_ACCESS_DENIED); return false; }
    const auto found = m_shared->keys.find(path);
    if (found == m_shared->keys.end()) { SetError(error, ERROR_FILE_NOT_FOUND); return false; }

    result = {};
    const auto& display = NormalizePath(found->second.displayPath) == path ? found->second.displayPath : path;
    const size_t firstSeparator = display.find(L'\\');
    if (fullName)
    {
        if (IsPathOrChild(path, L"hklm")) result.name = L"\\Registry\\Machine";
        else if (IsPathOrChild(path, L"hkcu")) result.name = NativeCurrentUserPath;
        else result.name = L"\\Registry\\User";
        if (firstSeparator != std::wstring::npos) result.name.append(display, firstSeparator, std::wstring::npos);
    }
    else
    {
        const size_t lastSeparator = display.find_last_of(L'\\');
        if (lastSeparator != std::wstring::npos) result.name = display.substr(lastSeparator + 1);
        else if (path == L"hklm") result.name = L"Machine";
        else if (path == L"hkcu") result.name = L"Win32Bridge";
        else result.name = L"User";
    }
    if (statistics) FillKeyStatisticsLocked(found->second, result);
    SetError(error, ERROR_SUCCESS);
    return true;
}

bool GuestRegistryContext::ReadSubKeyInfo(HKEY handle, DWORD index, bool statistics, KeyInfo& result, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    if (!EnsureInitializedLocked(error)) return false;
    std::wstring path;
    REGSAM access = 0;
    if (!ResolveLocked(handle, &path, &access, error)) return false;
    if (!HasAccess(access, KEY_ENUMERATE_SUB_KEYS)) { SetError(error, ERROR_ACCESS_DENIED); return false; }
    auto children = SubKeysLocked(path);
    if (index >= children.size()) { SetError(error, ERROR_NO_MORE_ITEMS); return false; }
    std::sort(children.begin(), children.end(), [](const auto& a, const auto& b)
    {
        return _wcsicmp(a.first.c_str(), b.first.c_str()) < 0;
    });
    result = {};
    result.name = std::move(children[index].first);
    if (statistics) FillKeyStatisticsLocked(*children[index].second, result);
    SetError(error, ERROR_SUCCESS);
    return true;
}

bool GuestRegistryContext::EnumKey(HKEY handle, DWORD index, LPWSTR name, LPDWORD characters, DWORD* error)
{
    if (!characters) { SetError(error, ERROR_INVALID_PARAMETER); return false; }
    KeyInfo info;
    if (!ReadSubKeyInfo(handle, index, false, info, error)) return false;
    const DWORD required = static_cast<DWORD>(info.name.size());
    if (!name || *characters <= required) { *characters = required; SetError(error, ERROR_MORE_DATA); return false; }
    memcpy(name, info.name.c_str(), (required + 1) * sizeof(wchar_t));
    *characters = required;
    SetError(error, ERROR_SUCCESS);
    return true;
}

const GuestRegistryContext::Value* GuestRegistryContext::FindValueAtLocked(HKEY handle, DWORD index, DWORD* error)
{
    const Key* key = FindValueKeyLocked(handle, error);
    if (!key) return nullptr;
    std::vector<const Value*> values; for (const auto& entry : key->values) values.push_back(&entry.second);
    std::sort(values.begin(), values.end(), [](const Value* a, const Value* b) { return _wcsicmp(a->name.c_str(), b->name.c_str()) < 0; });
    if (index >= values.size()) { SetError(error, ERROR_NO_MORE_ITEMS); return nullptr; }
    return values[index];
}

bool GuestRegistryContext::ReadValueAt(HKEY handle, DWORD index, std::wstring& name,
    DWORD& type, std::vector<BYTE>& data, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    const Value* value = FindValueAtLocked(handle, index, error);
    if (!value) return false;
    name = value->name;
    type = value->type;
    data = value->data;
    SetError(error, ERROR_SUCCESS);
    return true;
}

bool GuestRegistryContext::EnumValue(HKEY handle, DWORD index, LPWSTR name, LPDWORD characters,
    LPDWORD type, LPBYTE data, LPDWORD bytes, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    if (!characters) { SetError(error, ERROR_INVALID_PARAMETER); return false; }
    const Value* entry = FindValueAtLocked(handle, index, error);
    if (!entry) return false;
    const Value& value = *entry;
    const DWORD nameSize = static_cast<DWORD>(value.name.size());
    const DWORD dataSize = static_cast<DWORD>(value.data.size());
    if (type) *type = value.type;
    const DWORD suppliedDataBytes = bytes ? *bytes : 0;
    if (bytes) *bytes = dataSize;
    if (!name || *characters <= nameSize || (data && (!bytes || suppliedDataBytes < dataSize)))
    { *characters = nameSize; SetError(error, ERROR_MORE_DATA); return false; }
    memcpy(name, value.name.c_str(), (nameSize + 1) * sizeof(wchar_t)); *characters = nameSize;
    if (data && dataSize) memcpy(data, value.data.data(), dataSize);
    SetError(error, 0); return true;
}

bool GuestRegistryContext::QueryInfoKey(HKEY handle, LPDWORD subKeyCount, LPDWORD maximumSubKeyLength,
    LPDWORD valueCount, LPDWORD maximumValueNameLength, LPDWORD maximumValueDataLength,
    PFILETIME lastWriteTime, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock); if (!EnsureInitializedLocked(error)) return false;
    std::wstring path; REGSAM access = 0; if (!ResolveLocked(handle, &path, &access, error)) return false;
    const auto key = m_shared->keys.find(path); if (key == m_shared->keys.end()) { SetError(error, ERROR_FILE_NOT_FOUND); return false; }
    KeyInfo info;
    FillKeyStatisticsLocked(key->second, info);
    if (subKeyCount) *subKeyCount = info.subKeyCount;
    if (maximumSubKeyLength) *maximumSubKeyLength = info.maximumSubKeyLength;
    if (valueCount) *valueCount = info.valueCount;
    if (maximumValueNameLength) *maximumValueNameLength = info.maximumValueNameLength;
    if (maximumValueDataLength) *maximumValueDataLength = info.maximumValueDataLength;
    if (lastWriteTime) ZeroMemory(lastWriteTime, sizeof(*lastWriteTime));
    SetError(error, 0); return true;
}

bool GuestRegistryContext::Flush(DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    if (!m_shared->initialized) { SetError(error, 0); return true; }
    return SaveAllLocked(error);
}
bool GuestRegistryContext::FlushKey(HKEY handle, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    if (!EnsureInitializedLocked(error)) return false;
    std::wstring path;
    if (!ResolveLocked(handle, &path, nullptr, error)) return false;
    return SavePathLocked(path, error);
}

bool GuestRegistryContext::HasOpenHandle(HKEY key) const
{
    std::lock_guard<std::mutex> guard(m_shared->lock);
    const auto found = m_shared->handles.find(reinterpret_cast<ULONG_PTR>(key));
    return found != m_shared->handles.end() && found->second.owner == this;
}

bool GuestRegistryContext::CloseKey(HKEY handle, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_shared->lock); const auto found = m_shared->handles.find(reinterpret_cast<ULONG_PTR>(handle));
    if (found == m_shared->handles.end() || found->second.owner != this)
    { SetError(error, ERROR_INVALID_HANDLE); return false; }
    m_shared->handles.erase(found);
    SignalNotificationsLocked([&](const Notification& item) { return item.owner == this && item.key == handle; },
        NotificationResult::Cleanup);
    SetError(error, 0); return true;
}

GuestRegistryContext* Win32Bridge::Bridge::CurrentGuestRegistryContext() { return g_registry; }
GuestRegistryScope::GuestRegistryScope(GuestRegistryContext* value) : m_previous(g_registry) { g_registry = value; }
GuestRegistryScope::~GuestRegistryScope()
{
    if (g_registry && g_registry != m_previous) g_registry->EndNotificationThread(::GetCurrentThreadId());
    g_registry = m_previous;
}
