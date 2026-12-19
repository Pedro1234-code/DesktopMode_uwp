#include "pch.h"
#include "Bridge/DirectX/AudioShims.h"
#include "Bridge/GuestModule.h"
#include "Bridge/GuestRuntime.h"
#include <chrono>
#include <map>
#include <xaudio2.h>
#include <libloaderapi.h>
#include <mutex>
#include <new>

using namespace Win32Bridge::Bridge;

namespace
{
    // The two versions have different effects and processor defaults. Never
    // substitute one for the other or resolve an arbitrary guest DLL here.
    template<unsigned Version>
    FARPROC AudioExport(const char* name)
    {
        static const HMODULE module = ::LoadLibraryExW(
            Version == 8 ? L"xaudio2_8.dll" : L"xaudio2_9.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return module ? ::GetProcAddress(module, name) : nullptr;
    }

    class AudioEngine;
    std::mutex audioLock;
    AudioEngine* engines = nullptr;

    // Native audio threads have no guest TLS. Marshal synchronously so that
    // the source buffer and the callback object remain valid through return.
    // Only the registration path allocates. A single guest worker preserves
    // thread-local state between processing passes on the same engine.
    struct AudioDispatch
    {
        using Invoke = void (*)(void*);
        std::mutex lock;
        std::condition_variable changed;
        Invoke invoke = nullptr;
        void* argument = nullptr;
        bool executing = false;
        bool closed = false;

        void Close()
        {
            std::lock_guard<std::mutex> guard(lock);
            closed = true;
            changed.notify_all();
        }

        struct Lifetime
        {
            std::shared_ptr<AudioDispatch> dispatch = std::make_shared<AudioDispatch>();
            ~Lifetime()
            {
                // LaunchThread can skip entry on failed TLS attach or leave
                // the callback through SEH/ExitThread. Release the sender.
                std::lock_guard<std::mutex> guard(dispatch->lock);
                dispatch->closed = true;
                dispatch->executing = false;
                dispatch->invoke = nullptr;
                dispatch->changed.notify_all();
            }
        };

        static DWORD WINAPI Worker(void* context)
        {
            auto& queue = *static_cast<AudioDispatch*>(context);
            auto kernel = CurrentGuestKernelContext();
            for (;;)
            {
                Invoke call;
                void* arg;
                {
                    std::unique_lock<std::mutex> guard(queue.lock);
                    while (!queue.closed && !queue.invoke && !kernel->IsStopping())
                        queue.changed.wait_for(guard, std::chrono::milliseconds(25));
                    if (queue.closed || kernel->IsStopping()) return 0;
                    queue.executing = true;
                    call = queue.invoke;
                    arg = queue.argument;
                }
                call(arg);
                {
                    std::lock_guard<std::mutex> guard(queue.lock);
                    queue.executing = false;
                    queue.invoke = nullptr;
                    queue.changed.notify_all();
                }
            }
        }

        template<class Callback>
        void Send(Callback callback)
        {
            std::unique_lock<std::mutex> guard(lock);
            changed.wait(guard, [&] { return closed || !invoke; });
            if (closed) return;
            argument = &callback;
            invoke = [](void* value) { (*static_cast<Callback*>(value))(); };
            changed.notify_all();
            changed.wait(guard, [&] { return !invoke || argument != &callback || (closed && !executing); });
            if (closed && argument == &callback) invoke = nullptr;
        }
    };

    struct VoiceEvents final : IXAudio2VoiceCallback
    {
        AudioDispatch* queue = nullptr;
        IXAudio2VoiceCallback* guest = nullptr;
        void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32 bytes) override
        { queue->Send([=] { guest->OnVoiceProcessingPassStart(bytes); }); }
        void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() override
        { queue->Send([=] { guest->OnVoiceProcessingPassEnd(); }); }
        void STDMETHODCALLTYPE OnStreamEnd() override
        { queue->Send([=] { guest->OnStreamEnd(); }); }
        void STDMETHODCALLTYPE OnBufferStart(void* value) override
        { queue->Send([=] { guest->OnBufferStart(value); }); }
        void STDMETHODCALLTYPE OnBufferEnd(void* value) override
        { queue->Send([=] { guest->OnBufferEnd(value); }); }
        void STDMETHODCALLTYPE OnLoopEnd(void* value) override
        { queue->Send([=] { guest->OnLoopEnd(value); }); }
        void STDMETHODCALLTYPE OnVoiceError(void* value, HRESULT hr) override
        { queue->Send([=] { guest->OnVoiceError(value, hr); }); }
    };

    struct EngineEvents final : IXAudio2EngineCallback
    {
        AudioDispatch* queue = nullptr;
        IXAudio2EngineCallback* guest = nullptr;
        void STDMETHODCALLTYPE OnProcessingPassStart() override
        { queue->Send([=] { guest->OnProcessingPassStart(); }); }
        void STDMETHODCALLTYPE OnProcessingPassEnd() override
        { queue->Send([=] { guest->OnProcessingPassEnd(); }); }
        void STDMETHODCALLTYPE OnCriticalError(HRESULT hr) override
        { queue->Send([=] { guest->OnCriticalError(hr); }); }
    };

    // Keep the native voices, buffers and effects in the same engine. Only
    // the owning interface needs a proxy to observe the guest's final Release.
    class AudioEngine final : public IXAudio2
    {
    public:
        AudioEngine(GuestModuleLoader* process, IXAudio2* engine, unsigned version)
            : owner(process), native(engine), legacy(version == 8) {}
        GuestModuleLoader* const owner;
        IXAudio2* const native;
        const bool legacy;
        AudioEngine* next = nullptr;
        ULONG references = 1;
        bool closing = false;
        std::mutex eventLock;
        std::shared_ptr<AudioDispatch> dispatch;
        // Node addresses stay stable across insertions and voice destruction.
        std::map<IXAudio2VoiceCallback*, VoiceEvents> voices;
        std::map<IXAudio2EngineCallback*, EngineEvents> callbacks;

        template<class Guest, class Events>
        HRESULT EventsFor(Guest* cb, std::map<Guest*, Events>& table, Events** result)
        {
            try
            {
                std::lock_guard<std::mutex> guard(eventLock);
                if (!dispatch)
                {
                    auto runtime = CurrentGuestRuntime();
                    auto kernel = CurrentGuestKernelContext();
                    if (!runtime || !kernel || CurrentGuestModuleLoader() != owner || owner->AudioClosing())
                        return XAUDIO2_E_INVALID_CALL;
                    auto lifetime = std::make_shared<AudioDispatch::Lifetime>();
                    DWORD error = 0;
                    HANDLE thread = runtime->LaunchThread(0, AudioDispatch::Worker, lifetime->dispatch.get(),
                        0, nullptr, &error, false, THREAD_ALL_ACCESS, lifetime);
                    if (!thread) return HRESULT_FROM_WIN32(error ? error : ERROR_OPERATION_ABORTED);
                    kernel->CloseHandle(thread, nullptr);
                    dispatch = lifetime->dispatch;
                }
                auto& events = table[cb];
                if (!events.queue)
                {
                    events.queue = dispatch.get();
                    events.guest = cb;
                }
                *result = &events;
                return S_OK;
            }
            catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
        {
            if (!result) return E_POINTER;
            *result = nullptr;
            // The Windows 10 SDK only declares the IID for its target version.
            static const GUID iid28 = {0x60d8dac8, 0x5aa1, 0x4e8e, {0xb5,0x97,0x2f,0x5e,0x28,0x83,0xd4,0x84}};
            if (iid != __uuidof(IUnknown) && iid != (legacy ? iid28 : __uuidof(IXAudio2))) return E_NOINTERFACE;
            *result = static_cast<IXAudio2*>(this);
            AddRef();
            return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override
        {
            std::lock_guard<std::mutex> guard(audioLock);
            return ++references;
        }
        ULONG STDMETHODCALLTYPE Release() override
        {
            {
                std::lock_guard<std::mutex> guard(audioLock);
                if (--references) return references;
                auto link = &engines;
                while (*link && *link != this) link = &(*link)->next;
                if (*link) *link = next;
            }
            if (dispatch) dispatch->Close();
            native->Release();
            delete this;
            return 0;
        }
        HRESULT STDMETHODCALLTYPE RegisterForCallbacks(IXAudio2EngineCallback* cb) override
        {
            if (!cb) return E_INVALIDARG;
            EngineEvents* events = nullptr;
            const HRESULT hr = EventsFor(cb, callbacks, &events);
            return FAILED(hr) ? hr : native->RegisterForCallbacks(events);
        }
        void STDMETHODCALLTYPE UnregisterForCallbacks(IXAudio2EngineCallback* cb) override
        {
            EngineEvents* events = nullptr;
            {
                std::lock_guard<std::mutex> guard(eventLock);
                auto it = callbacks.find(cb);
                if (it != callbacks.end()) events = &it->second;
            }
            if (events) native->UnregisterForCallbacks(events);
        }
        HRESULT STDMETHODCALLTYPE CreateSourceVoice(IXAudio2SourceVoice** out, const WAVEFORMATEX* format,
            UINT32 flags, float ratio, IXAudio2VoiceCallback* cb, const XAUDIO2_VOICE_SENDS* sends,
            const XAUDIO2_EFFECT_CHAIN* effects) override
        {
            VoiceEvents* events = nullptr;
            if (cb)
            {
                if (out) *out = nullptr;
                const HRESULT hr = EventsFor(cb, voices, &events);
                if (FAILED(hr)) return hr;
            }
            return native->CreateSourceVoice(out, format, flags, ratio, events, sends, effects);
        }
        HRESULT STDMETHODCALLTYPE CreateSubmixVoice(IXAudio2SubmixVoice** out, UINT32 channels,
            UINT32 rate, UINT32 flags, UINT32 stage, const XAUDIO2_VOICE_SENDS* sends,
            const XAUDIO2_EFFECT_CHAIN* effects) override
        { return native->CreateSubmixVoice(out, channels, rate, flags, stage, sends, effects); }
        HRESULT STDMETHODCALLTYPE CreateMasteringVoice(IXAudio2MasteringVoice** out, UINT32 channels,
            UINT32 rate, UINT32 flags, LPCWSTR id, const XAUDIO2_EFFECT_CHAIN* effects,
            AUDIO_STREAM_CATEGORY category) override
        { return native->CreateMasteringVoice(out, channels, rate, flags, id, effects, category); }
        HRESULT STDMETHODCALLTYPE StartEngine() override
        {
            {
                std::lock_guard<std::mutex> guard(audioLock);
                if (closing) return XAUDIO2_E_INVALID_CALL;
            }
            return native->StartEngine();
        }
        void STDMETHODCALLTYPE StopEngine() override { native->StopEngine(); }
        HRESULT STDMETHODCALLTYPE CommitChanges(UINT32 set) override { return native->CommitChanges(set); }
        void STDMETHODCALLTYPE GetPerformanceData(XAUDIO2_PERFORMANCE_DATA* data) override
        { native->GetPerformanceData(data); }
        void STDMETHODCALLTYPE SetDebugConfiguration(const XAUDIO2_DEBUG_CONFIGURATION* config, void* reserved) override
        { native->SetDebugConfiguration(config, reserved); }
    };

    template<unsigned Version, bool WithVersion>
    HRESULT CreateEngine(IXAudio2** output, UINT32 flags, XAUDIO2_PROCESSOR processor, DWORD sdk)
    {
        if (!output) return E_POINTER;
        *output = nullptr;
        auto owner = CurrentGuestModuleLoader();
        if (!owner || owner->AudioClosing()) return E_UNEXPECTED;
        auto proc = AudioExport<Version>(WithVersion ? "XAudio2CreateWithVersionInfo" : "XAudio2Create");
        if (!proc) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        using Create = HRESULT (WINAPI*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR);
        using CreateVersioned = HRESULT (WINAPI*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR, DWORD);
        IXAudio2* native = nullptr;
        const HRESULT hr = WithVersion
            ? reinterpret_cast<CreateVersioned>(proc)(&native, flags, processor, sdk)
            : reinterpret_cast<Create>(proc)(&native, flags, processor);
        if (FAILED(hr)) return hr;
        if (!native) return E_UNEXPECTED;
        auto engine = new (std::nothrow) AudioEngine(owner, native, Version);
        if (!engine) { native->Release(); return E_OUTOFMEMORY; }
        {
            std::lock_guard<std::mutex> guard(audioLock);
            engine->next = engines;
            engines = engine;
        }
        *output = engine;
        return hr;
    }

    template<unsigned Version>
    HRESULT WINAPI CreateAudio(IXAudio2** out, UINT32 flags, XAUDIO2_PROCESSOR processor)
    { return CreateEngine<Version, false>(out, flags, processor, 0); }

    template<unsigned Version>
    HRESULT WINAPI CreateVersionedAudio(IXAudio2** out, UINT32 flags, XAUDIO2_PROCESSOR processor, DWORD sdk)
    { return CreateEngine<Version, true>(out, flags, processor, sdk); }

    template<unsigned Version>
    ULONGLONG AudioAddress(const std::wstring& name)
    {
        if (name == L"XAudio2Create" && AudioExport<Version>("XAudio2Create"))
            return reinterpret_cast<ULONGLONG>(&CreateAudio<Version>);
        if (name == L"XAudio2CreateWithVersionInfo" && AudioExport<Version>("XAudio2CreateWithVersionInfo"))
            return reinterpret_cast<ULONGLONG>(&CreateVersionedAudio<Version>);
        if (name == L"CreateAudioReverb") return reinterpret_cast<ULONGLONG>(AudioExport<Version>("CreateAudioReverb"));
        if (name == L"CreateAudioVolumeMeter") return reinterpret_cast<ULONGLONG>(AudioExport<Version>("CreateAudioVolumeMeter"));
        if (name == L"CreateFX") return reinterpret_cast<ULONGLONG>(AudioExport<Version>("CreateFX"));
        if (name == L"X3DAudioInitialize") return reinterpret_cast<ULONGLONG>(AudioExport<Version>("X3DAudioInitialize"));
        if (name == L"X3DAudioCalculate") return reinterpret_cast<ULONGLONG>(AudioExport<Version>("X3DAudioCalculate"));
        return 0;
    }
}

bool Win32Bridge::Bridge::HasHostXAudio(unsigned version)
{
    return version == 8 ? AudioExport<8>("XAudio2Create") != nullptr
        : version == 9 && AudioExport<9>("XAudio2Create") != nullptr;
}

ImportResolution Win32Bridge::Bridge::ResolveAudioImport(const ImportedSymbol& symbol)
{
    if (symbol.importedByOrdinal) return {};
    ULONGLONG address = 0;
    if (_wcsicmp(symbol.library.c_str(), L"xaudio2_8.dll") == 0) address = AudioAddress<8>(symbol.name);
    if (_wcsicmp(symbol.library.c_str(), L"xaudio2_9.dll") == 0) address = AudioAddress<9>(symbol.name);
    return address ? ImportResolution{ImportDisposition::NeedsBridge, L"Host XAudio2", address} : ImportResolution{};
}

void Win32Bridge::Bridge::StopGuestAudio(GuestModuleLoader* owner)
{
    if (!owner) return;
    owner->BeginAudioShutdown();
    // Guest workers have drained. Stop processing before TLS/DLL detach.
    // Never hold the list lock while waiting on a native audio callback.
    for (;;)
    {
        AudioEngine* engine;
        {
            std::lock_guard<std::mutex> guard(audioLock);
            engine = engines;
            while (engine && (engine->owner != owner || engine->closing)) engine = engine->next;
            if (!engine) return;
            engine->closing = true;
            ++engine->references;
        }
        engine->StopEngine();
        engine->Release();
    }
}

void Win32Bridge::Bridge::ReleaseGuestAudio(GuestModuleLoader* owner)
{
    for (;;)
    {
        AudioEngine* engine;
        {
            std::lock_guard<std::mutex> guard(audioLock);
            auto link = &engines;
            while (*link && (*link)->owner != owner) link = &(*link)->next;
            engine = *link;
            if (!engine) return;
            *link = engine->next;
        }
        engine->native->Release();
        delete engine;
    }
}
