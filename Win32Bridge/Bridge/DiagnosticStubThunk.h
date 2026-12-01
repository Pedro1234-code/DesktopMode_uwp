#pragma once

namespace Win32Bridge::Bridge
{
    using DiagnosticStubThunk = void (*)();

    struct DiagnosticApiEntry
    {
        const wchar_t* library;
        const wchar_t* name;
        unsigned short ordinal;
        DiagnosticStubThunk invoke;
    };

    struct DiagnosticApiShard
    {
        const DiagnosticApiEntry* entries;
        unsigned count;
    };

    [[noreturn]] void InvokeDiagnosticApiStub(unsigned index);

    template<unsigned Index>
    void DiagnosticStub()
    {
        InvokeDiagnosticApiStub(Index);
    }
}
