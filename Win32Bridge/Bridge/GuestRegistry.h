#pragma once

#include <windows.h>
#include "Bridge/GuestKernel.h"

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Win32Bridge { namespace Bridge {
    class GuestStorageContext;

    // Logical, guest-only registry. Its API is independent of the physical
    // hive format so the current compact store can later be replaced by REGF.
    class GuestRegistryContext final {
    public:
        static constexpr DWORD MaximumValueBytes = 32u * 1024u * 1024u;
        static constexpr wchar_t NativeCurrentUserPath[] = L"\\Registry\\User\\Win32Bridge";
        struct Hive { const wchar_t* root; const wchar_t* file; };

        explicit GuestRegistryContext(const std::shared_ptr<GuestStorageContext>& storage);
        ~GuestRegistryContext();
        GuestRegistryContext(const GuestRegistryContext&) = delete;
        GuestRegistryContext& operator=(const GuestRegistryContext&) = delete;
        bool Initialize(DWORD* error);
        bool OpenKey(HKEY parent, LPCWSTR subKey, REGSAM access, HKEY* result, DWORD* error,
            bool allocatePredefined = false);
        bool CreateKey(HKEY parent, LPCWSTR subKey, REGSAM access, HKEY* result, DWORD* disposition, DWORD* error,
            bool requireExistingParent = false);
        bool QueryValue(HKEY key, LPCWSTR name, LPDWORD type, LPBYTE data, LPDWORD bytes, DWORD* error);
        bool ReadValue(HKEY key, LPCWSTR name, DWORD& type, std::vector<BYTE>& data, DWORD* error);
        struct ValueData { DWORD type = REG_NONE; std::vector<BYTE> bytes; };
        bool ReadValues(HKEY key, const std::vector<std::wstring>& names, size_t maximumBytes,
            std::vector<ValueData>& values, DWORD* error);
        bool ReadValueAt(HKEY key, DWORD index, std::wstring& name, DWORD& type, std::vector<BYTE>& data, DWORD* error);
        bool SetValue(HKEY key, LPCWSTR name, DWORD type, const BYTE* data, DWORD bytes, DWORD* error);
        bool DeleteValue(HKEY key, LPCWSTR name, DWORD* error);
        bool DeleteKey(HKEY parent, LPCWSTR subKey, DWORD* error);
        bool DeleteOpenKey(HKEY key, DWORD* error);
        bool DeleteTree(HKEY parent, LPCWSTR subKey, DWORD* error);
        bool CopyTree(HKEY source, LPCWSTR subKey, HKEY destination, DWORD* error);
        bool RenameKey(HKEY key, LPCWSTR subKey, LPCWSTR newName, DWORD* error);
        struct KeyInfo
        {
            std::wstring name;
            DWORD subKeyCount = 0;
            DWORD maximumSubKeyLength = 0;
            DWORD valueCount = 0;
            DWORD maximumValueNameLength = 0;
            DWORD maximumValueDataLength = 0;
        };
        bool ReadKeyInfo(HKEY key, bool fullName, bool statistics, KeyInfo& result, DWORD* error);
        bool ReadSubKeyInfo(HKEY key, DWORD index, bool statistics, KeyInfo& result, DWORD* error);
        bool EnumKey(HKEY key, DWORD index, LPWSTR name, LPDWORD characters, DWORD* error);
        bool EnumValue(HKEY key, DWORD index, LPWSTR name, LPDWORD characters,
            LPDWORD type, LPBYTE data, LPDWORD bytes, DWORD* error);
        bool QueryInfoKey(HKEY key, LPDWORD subKeyCount, LPDWORD maximumSubKeyLength,
            LPDWORD valueCount, LPDWORD maximumValueNameLength, LPDWORD maximumValueDataLength,
            PFILETIME lastWriteTime, DWORD* error);
        bool Flush(DWORD* error);
        bool FlushKey(HKEY key, DWORD* error);
        bool CloseKey(HKEY key, DWORD* error);
        bool HasOpenHandle(HKEY key) const;
        enum class NotificationResult { Pending, Changed, Cleanup, OwnerExiting };
        using NotificationCompletion = std::function<void(NotificationResult)>;
        bool NotifyChange(HKEY key, bool subtree, DWORD filter, const GuestKernelContext::IoEvent& event,
            DWORD process, DWORD thread, ULONGLONG& registration, DWORD* error,
            NotificationCompletion completion = {}, HKEY secondaryKey = nullptr);
        void CancelNotification(ULONGLONG registration);
        void EndNotificationThread(DWORD thread);
        void EndNotificationProcess(DWORD process);

    private:
        struct Value { std::wstring name; DWORD type = REG_NONE; std::vector<BYTE> data; };
        struct Key { std::wstring path; std::wstring displayPath; std::unordered_map<std::wstring, Value> values; };
        using KeyTable = std::unordered_map<std::wstring, Key>;
        struct Handle
        {
            const GuestRegistryContext* owner;
            std::wstring path;
            REGSAM access = 0;
            bool deleted = false;
            DWORD notificationFilter = 0;
            bool notificationSubtree = false;
            bool notificationConfigured = false;
            bool notificationPending = false;
        };
        struct Notification
        {
            const GuestRegistryContext* owner;
            HKEY key;
            DWORD process;
            DWORD thread;
            std::wstring path;
            DWORD filter;
            bool subtree;
            ULONGLONG registration;
            GuestKernelContext::IoEvent event;
            NotificationCompletion completion;
            std::wstring secondaryPath;
        };

        bool EnsureInitializedLocked(DWORD* error);
        struct SharedState;
        static std::shared_ptr<SharedState> AcquireSharedState(const std::shared_ptr<GuestStorageContext>& storage);
        bool ResolveLocked(HKEY key, std::wstring* path, REGSAM* access, DWORD* error) const;
        const Value* FindValueLocked(HKEY key, LPCWSTR name, DWORD* error);
        const Key* FindValueKeyLocked(HKEY key, DWORD* error);
        const Value* FindValueAtLocked(HKEY key, DWORD index, DWORD* error);
        bool DeleteKeyLocked(const std::wstring& path, DWORD* error);
        std::vector<std::pair<std::wstring, const Key*>> SubKeysLocked(const std::wstring& path) const;
        void FillKeyStatisticsLocked(const Key& key, KeyInfo& info) const;
        void PublishNotificationLocked(std::wstring_view path, DWORD filter, bool keyRemoved = false);
        template<typename Matches>
        void SignalNotificationsLocked(Matches matches, NotificationResult result = NotificationResult::Changed);
        bool ComposePathLocked(HKEY parent, LPCWSTR subKey, std::wstring* path,
            std::wstring* displayPath, REGSAM* parentAccess, DWORD* error) const;
        bool LoadHiveLocked(const Hive& hive, bool* existed, DWORD* error);
        bool SaveHiveLocked(const Hive& hive, DWORD* error) const;
        bool CommitTreeLocked(const Hive& hive, KeyTable changes,
            const std::vector<std::wstring>& removals, DWORD* error);
        bool SavePathLocked(const std::wstring& path, DWORD* error) const;
        bool SaveAllLocked(DWORD* error) const;
        void SeedDefaultsLocked();
        void EnsureKeyHierarchyLocked(const std::wstring& path, const std::wstring& displayPath);
        const Hive* HiveForPath(const std::wstring& path) const;
        static std::wstring Normalize(LPCWSTR value);
        static std::wstring NormalizePath(const std::wstring& value, bool preserveCase = false);
        static std::wstring CanonicalizeAlias(const std::wstring& value);
        static bool IsPathOrChild(std::wstring_view path, std::wstring_view root);

        const std::shared_ptr<SharedState> m_shared;
    };

    GuestRegistryContext* CurrentGuestRegistryContext();
    class GuestRegistryScope final { public: explicit GuestRegistryScope(GuestRegistryContext*); ~GuestRegistryScope(); private: GuestRegistryContext* m_previous; };
} }
