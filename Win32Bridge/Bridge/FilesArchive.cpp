// 7-Zip 26.02 public COM ABI (IStream.h, IProgress.h, IPassword.h,
// Archive/IArchive.h). File I/O stays in Files, including picker-granted access.
#include <windows.h>
#include <propidl.h>
#include <oleauto.h>
#include <atomic>

namespace {
using U64 = unsigned long long;
using Callback = long long (WINAPI *)(void*, int, void*, long long, long long);
constexpr GUID InterfaceId(BYTE group, BYTE id)
{
    return {0x23170f69, 0x40c1, 0x278a, {0,0,0,group,0,id,0,0}};
}
struct Input : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Read(void*, UINT, UINT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Seek(long long, UINT, U64*) = 0;
};
struct Output : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Write(const void*, UINT, UINT*) = 0;
};
struct Password : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CryptoGetTextPassword(BSTR*) = 0;
};
struct Opening : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetTotal(const U64*, const U64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCompleted(const U64*, const U64*) = 0;
};
struct Extracting : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetTotal(U64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCompleted(const U64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetStream(UINT, Output**, int) = 0;
    virtual HRESULT STDMETHODCALLTYPE PrepareOperation(int) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetOperationResult(int) = 0;
};
// Only the first five IInArchive methods are called.
struct Archive : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Open(Input*, const U64*, Opening*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetNumberOfItems(UINT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProperty(UINT, PROPID, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Extract(const UINT*, UINT, int, Extracting*) = 0;
};

struct Session final : Input, Output, Opening, Extracting, Password {
    Archive* archive;
    Callback call;
    void* state;
    const wchar_t* password;
    std::atomic<U64> total{0};
    std::atomic<bool> passwordRequested{false};
    int result = 0;

    Session(Archive* a, Callback c, void* s, const wchar_t* p)
        : archive(a), call(c), state(s), password(p) {}
    // Borrowed for the synchronous Open/Extract/Close sequence. Release the
    // archive itself before the session goes out of scope.
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        *out = nullptr;
        if (id == __uuidof(IUnknown) || id == InterfaceId(3,1) || id == InterfaceId(3,3)) *out = static_cast<Input*>(this);
        else if (id == InterfaceId(3,2)) *out = static_cast<Output*>(this);
        else if (id == InterfaceId(5,0x10)) *out = static_cast<Password*>(this);
        else if (id == InterfaceId(6,0x10)) *out = static_cast<Opening*>(this);
        else if (id == InterfaceId(6,0x20) || id == InterfaceId(0,5)) *out = static_cast<Extracting*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Read(void* buffer, UINT count, UINT* done) override {
        auto n = call(state,0,buffer,count,0);
        if (done) *done = n < 0 ? 0 : static_cast<UINT>(n);
        return n < 0 ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE Seek(long long offset, UINT origin, U64* pos) override {
        auto n = call(state,1,nullptr,offset,origin);
        if (n < 0) return E_FAIL;
        if (pos) *pos = n;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Write(const void* buffer, UINT count, UINT* done) override {
        auto n = call(state,2,const_cast<void*>(buffer),count,0);
        if (done) *done = n < 0 ? 0 : static_cast<UINT>(n);
        return n < 0 ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE CryptoGetTextPassword(BSTR* value) override {
        passwordRequested = true;
        *value = password ? SysAllocString(password) : nullptr;
        return *value ? S_OK : E_ABORT;
    }
    HRESULT STDMETHODCALLTYPE SetTotal(const U64*, const U64*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetCompleted(const U64*, const U64*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetTotal(U64 bytes) override { total = bytes; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetCompleted(const U64* bytes) override {
        return call(state,5,nullptr,bytes ? *bytes : 0,total.load()) < 0 ? E_ABORT : S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStream(UINT index, Output** stream, int mode) override {
        *stream = nullptr;
        if (mode != 0) return S_OK;
        PROPVARIANT path{}, dir{};
        HRESULT hr = archive->GetProperty(index,3,&path);
        if (hr == S_OK) hr = archive->GetProperty(index,6,&dir);
        if (hr == S_OK) {
            bool folder = dir.vt == VT_BOOL && dir.boolVal != VARIANT_FALSE;
            if (path.vt != VT_BSTR || !path.bstrVal) hr = E_INVALIDARG;
            else if (call(state,3,path.bstrVal,SysStringLen(path.bstrVal),folder) < 0) hr = E_ABORT;
            else if (!folder) { *stream = static_cast<Output*>(this); AddRef(); }
        }
        PropVariantClear(&path);
        PropVariantClear(&dir);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE PrepareOperation(int) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetOperationResult(int code) override {
        if (code) result = code;
        return call(state,4,nullptr,code,0) < 0 || code ? E_ABORT : S_OK;
    }
};
}

extern "C" __declspec(dllexport) int WINAPI FilesExtract7Zip(
    int format, int test, const wchar_t* password, Callback call, void* state)
{
    // Only the package's own DLL is eligible. Never search the archive directory.
    static HMODULE module = LoadPackagedLibrary(L"ArchiveTools\\7z.dll",0);
    using Factory = HRESULT (WINAPI *)(const GUID*,const GUID*,void**);
    auto create = module ? reinterpret_cast<Factory>(GetProcAddress(module,"CreateObject")) : nullptr;
    if (!create) return -1;
    GUID cls = {0x23170f69,0x40c1,0x278a,{0x10,0,0,1,0x10,static_cast<BYTE>(format),0,0}};
    const GUID iid = InterfaceId(6,0x60);
    Archive* archive = nullptr;
    if (create(&cls,&iid,reinterpret_cast<void**>(&archive)) != S_OK || !archive) return -1;
    Session session(archive,call,state,password);
    HRESULT hr = archive->Open(&session,nullptr,&session);
    bool opened = hr == S_OK;
    if (opened) hr = archive->Extract(nullptr,0xffffffffu,test,&session);
    archive->Close();
    archive->Release();
    if (hr == S_OK && !session.result) return 0;
    if (session.result == 9 || (session.passwordRequested && (!password || !opened ||
        session.result == 2 || session.result == 3))) return -2;
    if (!opened) return -1;
    return session.result ? session.result : -3;
}
