# Run from a Visual Studio developer shell with clang-repl on PATH.
$ErrorActionPreference = 'Stop'
Push-Location (Split-Path -Parent $PSScriptRoot)
try {
    foreach ($probe in @(
        @{ Source = 'Test-X86Cpu.cpp'; Check = 'CheckCpu(false) && CheckCpu(true) && CheckTls(false) && CheckTls(true) && CheckHeap()' },
        @{ Source = 'Test-PeWidths.cpp'; Check = 'CheckPe32() && CheckPe64() && CheckX86Imports()' }
        @{ Source = 'Test-X86Files.cpp'; Check = 'CheckFiles()' }
        @{ Source = 'Test-X86Runtime.cpp'; Check = 'CheckRuntime() && CheckGui()' }
    )) {
        $source = $probe.Source
        $code = @"
#include "Tools/$source"
printf("RESULT=%d\n", int($($probe.Check)));
%quit
"@
        # clang-repl does not link MSVC's compiled SIMD string search helpers.
        # These single-threaded probes also lack the MSVC TLS guard runtime.
        $result = $code | & clang-repl --Xcc=-I. --Xcc=-std=c++17 --Xcc=-fno-threadsafe-statics --Xcc=-D_USE_STD_VECTOR_ALGORITHMS=0 2>&1
        if ($LASTEXITCODE -ne 0 -or ($result -join "`n") -notmatch 'RESULT=1\b') {
            throw "$source failed`n$($result -join "`n")"
        }
        Write-Output "$source PASS"
    }
}
finally {
    Pop-Location
}
