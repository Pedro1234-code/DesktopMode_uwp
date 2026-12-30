# Win32Bridge

<img width="1280" height="720" alt="Win32Bridge running inside Desktop Mode" src="https://github.com/user-attachments/assets/46d8e2f3-2ae6-495b-bfb1-903d148ac57a" />

Win32Bridge is an experimental compatibility layer for running native Windows x64 applications inside the Desktop Mode UWP shell. Its main targets are Windows UWP and Xbox Developer Mode. Guest machine code executes on the host CPU inside the runtime process. The bridge maps PE images, supplies guest-facing Win32 APIs, and presents application windows or console output through the shell.

## Long-term compatibility target

Win32Bridge targets broad application compatibility with Windows 7 x64 (NT 6.1). Use NT 6.1 application behavior as the reference for loader, API, and subsystem contracts. Windows UWP and Xbox Developer Mode are the host environments.

Use the [Windows 7 x64 export map](EXPORT-MAP.md) to track API coverage. Prioritize imports and behavior shared by multiple applications, including those required by their dependencies. Validate representative application workflows on the host alongside export coverage.

## Hybrid host architecture

Win32Bridge reuses host NT services by resource family and keeps guest identity and object ownership under the bridge. The x64 implementation includes selected native USER32 and GDI32 operations, offscreen painting for classic controls, read-only file sections, manual event waits, and XmlLite factories. The architecture notes track fallback behavior, desktop test evidence, and pending Xbox validation. [Hybrid-NT-x64.md](Hybrid-NT-x64.md)

## Compatibility map

![Win32Bridge progress by API family and subsystem. Green shows implemented milestones, amber shows partial milestones, and slate shows planned milestones.](compatibility-progress.svg)

Each segment is one milestone. See the [detailed compatibility inventory](COMPATIBILITY.md) for counts by library and the status of every tracked capability. The count in each tile shows implemented milestones out of the tracked total for that area. Amber covers partial, stubbed, or host-dependent implementations. Slate covers planned, deferred, and out-of-scope work. Windows export coverage and Xbox test results are separate measures.

To update the map and inventory, edit the [milestone list](Tools/Generate-CompatibilityMap.py) and run `python Win32Bridge/Tools/Generate-CompatibilityMap.py` from the repository root.

## Execution model

1. Desktop Mode launches a runtime session from Files, a guest Start Menu shortcut, or the Terminal entry.
2. [RuntimeSession](RuntimeSession.cpp) reads the selected executable from its original storage location, including user-authorized removable media. [PeImage, PeMapper, and RuntimeImage](Bridge/RuntimeImage.cpp) map the PE32+ image in memory, apply relocations and section protections, register x64 unwind metadata, and prepare thread-local storage.
3. [ImportBinder](Bridge/ImportBinder.cpp) and [GuestModule](Bridge/GuestModule.cpp) bind imports and resolve guest dependencies by module, name, or ordinal. Resolution includes delay imports, forwarded exports, API-set mapping, and activation-context redirects. DLL and TLS callbacks participate in process and thread initialization and teardown.
4. [GuestRuntime](Bridge/GuestRuntime.cpp) sets up the guest environment and transfers execution to the entry point. GUI applications use virtual HWNDs in a shell-managed window. Console applications use the virtual console and the shell's Terminal frontend.

Import resolution can select a bridge implementation, a supported host API, or an export from a mapped guest DLL. Generated export aliases and optional stubs help resolve some imports. A resolved symbol establishes that an entry point is available. Its behavior depends on the implementation behind it.

Loose executables opened from Files appear to the guest under `C:\PortableApps\<folder>\<executable>`. The selected folder supplies app-local DLLs and other files as a read-only layer under that path. Writes through that path go to the guest's local `drive_c` overlay. The removable-media folder authorized in Files is also accessible separately at `C:\Users\Default\Documents\external`.

### Optional API stubs

The [optional stub catalog](Bridge/OptionalApiStubs.inl) supplies callable entry points for selected NT 6.1 exports. The resolver prefers concrete bindings, including working aliases and guest DLL exports. A catalogued stub can satisfy the import when the DLL or export is absent. Each stub returns the result appropriate for an unavailable optional feature, so the application's own fallback determines whether it can continue.

The import report shows the stub binding. The first invocation per guest process and API is logged in `Win32Bridge-runtime.log` as `STUB CALL: pid=<id> <dll>!<export> ordinal=<id>` when the NT 6.1 ordinal is known. Use those events to prioritize implementing the functions apps actually call.

Run `python Win32Bridge/Tools/Generate-ApiStubs.py` from the repository root to regenerate the stub catalogs and [per-library report](GENERATED-STUBS.md). The generator reads the NT 6.1 export JSON and local ReactOS specifications. Use `--check` to verify the checked-in output and `--reference` or `--reactos` to supply another source directory. Update the existing export map with `python Win32Bridge/Tools/Generate-ExportMap.py`.

The generator also reads the checked-in PE export classification from `Tools/nt61-pe-export-kinds.json`. To refresh it, run `python Win32Bridge/Tools/Extract-ExportKinds.py --system32 <path>` against an offline AMD64 Windows image. The default path is `GuestApps/W7PE/Windows/System32` under the Bridge. The extractor requires an exact hash match per library and checks the name, ordinal and forwarder against the reference. New callable entries require an export RVA that matches a function start in the AMD64 unwind table and resides in a non-writable executable code section. This matters because data can share a section with code. ReactOS specifications supply additional classification, including leaf functions without unwind entries. The output contains metadata only. The Windows binaries stay local and are unnecessary for regenerating the stubs from that metadata.

Generated typed stubs use reviewed signatures and failure contracts. Add new contracts to the generator. It omits entries when the source audit finds an existing binding or an alias to one.

The generator follows reference forwarders through named exports, ordinals, and API-set targets. A known concrete binding can serve as a fallback after guest DLL lookup. A forwarder with a confirmed callable destination can receive a diagnostic stub when the destination has no binding. Broken chains, cycles, and unclassified destinations stay in the per-library report.

Release x64 includes diagnostic stubs by default, including when Visual Studio builds the shell for Xbox deployment. Once actual resolution fails, the loader can satisfy a static import of a function classified by the ReactOS spec. Calling that stub emits the same log message and raises noncontinuable `STATUS_NOT_IMPLEMENTED` through guest exception handling. Dynamic `GetProcAddress` lookups retain their existing behavior. Use `/p:Win32BridgeDiagnosticStubs=false` to disable this in Release x64 or `/p:Win32BridgeDiagnosticStubs=true` to enable it in another x64 configuration.

### Reusing x64 libraries

The [XmlLite provider](Bridge/HostXmlLite.h) binds the six named Windows SDK reader and writer factories to the host through WindowsApp.lib. The application supplies COM streams, so opening a virtual file remains the responsibility of the guest file and stream services. The provider requires no Windows 7 files. The SDK imports require an OS with the corresponding XmlLite contracts.

At x64 preparation, `HOST INVENTORY` records exports visible in already loaded modules. A plus indicates an address returned by GetProcAddress, a minus indicates lookup failure, and “not observed” means the module was absent from the snapshot. The snapshot depends on what the shell has loaded, including the runtime's own dependencies.

Run **XmlLite DLL and XML entity decoding** in SystemValidation to check module identity, dynamic lookup, writing and reading an in-memory XML document, entity decoding and end of document. To compare a guest implementation, place a compatible x64 xmllite.dll beside the executable and list it in SystemValidation.exe.dll-overrides. Check for `DLL OVERRIDE ACTIVE` in the runtime log to verify image selection. Use separate sessions for the two runs.

The [library preference policy](Bridge/LibraryPolicy.h) selects guest-first resolution for MSVCP140 and its app variant. Explicit loads of DWMAPI, UXTHEME, WER, POWRPROF and WINMM prefer guest images while static imports retain their existing bridge bindings. Other modules default to the bridge resolver. An explicit eligible profile entry takes priority over these defaults.

For optional offline analysis run `python Tools/Audit-LibraryReuse.py --directory PATH_TO_SYSTEM32 --output reuse.json`. The report splits direct and delayed imports, lists forwarders, and locates Wine and ReactOS source directories. Source registration matches can include partial implementations. Wine's xmllite builds reader.c and writer.c. The ReactOS build also specifies msvcrt, kernel32 and ntdll imports. Neither source tree is required for host XmlLite.

### Guest System32 defaults for x64

The x64 Shell package provisions seven guest DLLs in `drive_c\Windows\System32`. The loader selects them on demand for ordinary AMD64 processes, including children. It uses whole LiberNT images for `ucrtbase.dll`, `msvcrt.dll` and `comctl32.dll` v5. Selected USER32, GDI32 and MMIO functions use `libernt-user32.dll`, `libernt-gdi32.dll`, `bridgewin32u.dll` and `libernt-mmio.dll` behind the existing virtual modules. The [hybrid architecture notes](Hybrid-NT-x64.md) cover the service boundaries, provenance and tests.

A private profile takes precedence. Prefix an entry with a minus sign, e.g. `-comctl32.dll`, to disable that default for one process. The first entry per DLL wins. An omitted entry keeps its global default. The loader checks each global image against the staged [catalog](Bridge/LiberNTSystem.inc) and checks required static imports from the main EXE before binding. Missing or unrecognized files and missing required exports retain the Bridge route for the entire module. The loader does not switch providers after binding. Later plugin imports and delay loads can still fail.

Use `python Tools\Test-LiberNTSystem.py` from an x64 Native Tools prompt for an isolated PC check. When deliberately replacing binaries, regenerate the catalog using `python Tools\Stage-LiberNTSystem.py` after staging the matching bundles. The Shell copies only missing files. An existing guest file of a different version stays in place and logs `DLL SYSTEM FALLBACK`.

### App-local DLL overrides

For an isolated x64 common-controls experiment, run `Tools\Build-LiberNTControls.ps1` in an x64 VS developer shell with LLVM lld-link on PATH. The script builds the 29 C sources in the local LiberNT checkout's comctl32 target, the English resources and the export table from its spec. It adapts SDK declarations, critical-section debug labels, Wine diagnostics, SEH and version resources in a separate working directory. This targets the v5 implementation. Credits and licensing are in the [LiberNT sources](https://github.com/LiberNT/LiberNT/tree/main/dll/win32/comctl32), derived from ReactOS and Wine.

Keep `LiberNTControls.exe`, `comctl32.dll` and `LiberNTControls.exe.dll-overrides` together in a dedicated guest folder. Launch the EXE. Its log records the module owning the ListView class procedure, checks the full path against the adjacent DLL and verifies a text round trip. The probe uses a qualified path because Windows can select its own WinSxS image for an unqualified load. The sidecar covers additional basename requests in the Bridge. A native Windows pass verifies the test DLL against Windows USER32/GDI32. A separate guest run is required to establish Bridge compatibility.

To select an app-supplied library, place the x64 DLL and a text file named after the full executable name plus `.dll-overrides` beside the executable. For example, `game.exe.dll-overrides` can contain:

```text
# Use the D3D9 implementation shipped with this application.
d3d9.dll
```

The profile is read at guest startup. Use one DLL basename per line, with optional blank lines and `#` comments. Eligible desktop libraries include `xmllite.dll`, `msimg32.dll`, `shlwapi.dll`, `version.dll`, `comctl32.dll`, `comdlg32.dll`, `gdiplus.dll` and `riched20.dll`. The [loader allowlist](Bridge/GuestModule.cpp) also covers graphics, audio and input libraries. Other entries are ignored with a diagnostic.

A configured module takes precedence when requested by basename, including delay loads and dynamic lookups. A missing DLL, failed initialization, or missing export is reported through the corresponding loader error. Paths resolving to guest System32 share the same provider as the basename. Other explicit paths and resource-only mappings keep their existing behavior. Each child executable reads its own profile. Check the runtime log for `DLL OVERRIDE ACTIVE` and the final import report for bindings from the app-local image.

## Implemented subsystems

| Area | Current implementation |
| --- | --- |
| Audio | XAudio2 2.8 and 2.9 use the matching host DLL when available. Engines stop before DLL detach. The first engine or voice callback registration starts a guest worker with guest TLS and process context. Synchronous dispatch preserves buffer lifetime and adds scheduling overhead. Voices, effects and X3DAudio use native interfaces. Custom effect callbacks, IXAudio2Extension and legacy 2.7 activation remain outside this adapter. |
| Direct2D and DirectWrite | Native factories, layout and matrix helpers. The direct device and context creation exports unwrap guest DXGI devices and surfaces. Native factory methods do not automatically translate virtual HWNDs, HDCs, file paths or guest COM proxies. |
| PE resources and activation | Resource lookup by type and name, string tables, menu and dialog templates, icons, bitmaps, cursors, version information, and raw resources. The [x64 message formatter](Bridge/GuestMessages.h) reads guest RT_MESSAGETABLE resources and delegates string inserts and system messages to UWP FormatMessageA/W. It uses exact explicit languages or the first available language for zero. [Isolated tests](Tools/Test-GuestMessages.cpp) use a synthetic resource. Manifest support includes activation contexts, guest assembly lookup, and Common Controls redirection. See [GuestResources](Bridge/GuestResources.cpp) and [ActivationContext](Bridge/ActivationContext.cpp). |
| USER32 and Common Controls | Virtual window classes, focus and modality, message queues and cross-thread sends, invalidation and paint regions, menu and context-menu tracking, accelerators, dialog navigation, and property-sheet pages. Built-in controls include Edit, ListView, TreeView, Tab, Toolbar, Rebar, and StatusBar. Message, notification, and custom-draw coverage varies by control. See [GuestWindow](Bridge/GuestWindow.cpp), [GuestMessageQueue](Bridge/GuestMessageQueue.cpp), and [Common Controls](Bridge/CommonControlsShims.cpp). |
| GDI and text | MiniGDI device contexts, transforms and clipping regions, paths and drawing primitives, DIBs, raster operations, alpha and transparent blits, and DirectWrite-backed text layout and metrics. See [GDI sources](Bridge/GDI/). |
| DirectX | Host-backed D3D11 and D3D12 rendering with windowed DXGI presentation. The GPU surface takes over after the first submitted frame. D3D11 preserves guest COM identity across contexts, buffers, textures, views, direct DXGI surfaces and keyed mutexes. Subresource surfaces retain a separate identity and return their guest parent. D3D12 includes wrapped queues and fences and a device factory that checks host SDK availability. See [DirectX sources](Bridge/DirectX/) and [GraphicsContracts](GuestApps/GraphicsContracts/README.md). |
| Files and synchronization | Virtual drive C: backed by app-local storage, guest handles and share modes, handle duplication and inheritance, mappings, named pipes, directory changes, byte-range locks, and overlapped and native file I/O with cancellation and completion ports. Includes guest events, mutexes, semaphores, and timers. See [File handles](Tools/FILE-HANDLES.md) and [Pipes](Tools/PIPES.md). |
| Processes and console | CreateProcessA/W launches supported PEs with guest process and thread handles. The bridge supports suspended startup and `STARTUPINFOEX` handle lists for selective inheritance. Toolhelp and PSAPI expose guest state within the session. Console support includes screen buffers, input records, standard streams, file and pipe redirection, and terminal presentation. See [GuestRuntime](Bridge/GuestRuntime.cpp), [Console](Tools/CONSOLE.md), and [Terminal](Tools/TERMINAL.md). |
| Registry | A persistent guest registry with machine and user hives. SYSTEM and SOFTWARE are stored under `drive_c\Windows\System32\config`, and the default user hive is stored as `drive_c\Users\Default\NTUSER.DAT`. These files use the bridge's own serialized format. See [GuestRegistry](Bridge/GuestRegistry.cpp). |
| C and C++ runtime | CRT adapters for startup, heap and aligned allocation, descriptors and stdio, formatting and scanning, locale and multibyte conversions, and console I/O. The x64 C++ exception path includes MSVC exception metadata handling, RTTI, and exception pointer support. See [CRT sources](Bridge/CRT/), [CRT exception handling](Tools/CRT-EH.md), and [CRT streams](Tools/CRT-STREAMS.md). |
| Shell integration | Virtual file dialogs, Shell folder and context-menu interfaces, a properties verb backed by guest file metadata, and Start Menu discovery of guest .lnk files. The shell reads PE icons for shortcuts and running windows. See [Shell32 shims](Bridge/Shell32Shims.cpp), [File dialog COM support](Bridge/FileDialogCom.inl), and [Start shortcuts](../factoryos-10x-shell/Services/GuestRuntime/Win32StartShortcuts.cs). |

## Running and validating

Open an x64 executable from **Files** in Desktop Mode. Keep its companion DLLs and data files in the directory structure expected by the application. After guest Windows files have been provisioned, the **Terminal** entry launches the guest CMD. Shortcuts under the guest Start Menu directories can also provide launch entries.

Use the import and runtime logs in the app's LocalState to distinguish a missing import from a failure during initialization or later execution. When emitted, the crash log adds native exception details. [Audit-GuestImports.py](Tools/Audit-GuestImports.py) supports static triage of PE imports. Resolution audits alone do not exercise the APIs.

| Test asset | What it checks |
| --- | --- |
| [FileHandleContracts](GuestApps/FileHandleContracts/README.md) | File descriptions, handle lifetime, synchronization, I/O, process and thread shutdown, suspended startup, lookup by guest ID, and selective inheritance of guest handles. The latest process and inheritance checks await a build and Xbox run. |
| [DialogContracts](GuestApps/DialogContracts/README.md) | Dialog behavior and message routing. |
| [GraphicsContracts](GuestApps/GraphicsContracts/README.md) | D3D11 and D3D12 presentation and resize, plus D3D11 resource and surface identity, keyed mutexes, GPU completion events, D3D11On12 and selected shared-handle and factory paths. The latest fixture checks await a Bridge build and Xbox run. |
| [Xbox validation suite](GuestApps/Validation/README.md) | Six menu-driven test apps staged in `C:\Windows\test_apps`, with one log per executable. |
| [BridgeTests](GuestApps/BridgeTests/) | Focused CRT, console, loader, and other compatibility fixtures. |

7-Zip, classic Notepad, Notepad++, and CMD have been used during development. These are application test targets. Compatibility varies with the executable version, exercised feature, build, and host. A successful launch is only one part of validation.

## Planned work

- **Loader and imports.** Expand API behavior based on shared contracts and real binaries. Continue testing dependency search and initialization order, unload and unwind edge cases, and import resolution across application-local and system module layouts. Use ReactOS and primary Windows documentation as references for semantics.
- **Windowing and controls.** Improve paint, clipping, resize and focus behavior, nested modal loops, owner-draw notifications, and the fidelity of common controls. Exercise these paths through operations such as opening, saving, editing, and closing documents.
- **CRT and C++.** Expand dynamic MSVCP/STL coverage and verify ABI compatibility across modules. Finish console locale and code-page edge cases and validate exception propagation across guest DLL boundaries.
- **DirectX.** Extend sharing by name and access rights, resolve Direct2D and WinRT resource interoperability, and preserve D3D12 identity through command lists, heaps and resources. Validate the first-frame handoff, resize, device-loss recovery and D3D12 SDK selection on Windows UWP and Xbox. D3D12 features depend on the host runtime.
- **Storage and system services.** Local file renames preserve handle paths, share modes, and byte-range locks. Remaining filesystem work includes case-only renames, stronger directory move atomicity, and file identity across path aliases and overlay boundaries. Plan REGF-compatible hives and broaden COM and activation-context contracts. Full host WinSxS integration and language fallback remain future work.
- **Release validation.** Run the contract fixtures and representative GUI, console, and graphics workloads on Windows UWP and Xbox. Record results per host and build. Networking is deferred.

## Experimental PE32 execution

The x64 host can select a separate [i386 backend](Bridge/X86/GuestX86.cpp) for PE32 applications. The reader checks the machine and optional header together and uses four-byte import slots. The mapper handles HIGHLOW relocations and keeps guest addresses independent of host pointers. The CPU reserves 4 GiB of virtual address space and commits read/write pages for the image, stack, command lines and initial process structures. Guest instructions are interpreted or executed from a cache of decoded blocks. This path emits no native machine code.

The first target is [X86Validation](GuestApps/Validation/X86Validation.cpp), a freestanding console executable with an [i386 dependency](GuestApps/Validation/X86Dependency.cpp). The main thread receives a static TLS vector at FS:[0x2c], initialized data and zero fill, process attach and detach callbacks, and independent dynamic TLS slots. The x86 adapters cover selected KERNEL32, KERNELBASE, USER32, GDI32 and CRT calls. LocalAlloc currently accepts fixed blocks only. RaiseException walks guest FS:[0] and then the guest top-level filter. MSVC EH4 scope processing and full fault delivery remain incomplete. The x64 export map does not measure x86 coverage. Run `python Tools/Audit-GuestImports.py path/to/app.exe` to compare an i386 image with the checked-in PE32 function and data adapters. The audit flags delayed imports in the JSON output (--output) and cannot predict guest DLL availability or execution. Unhandled static imports fail preparation. The backend does not yet start worker threads or the CLR, implement general CRT or GUI calls, or guarantee complete instruction and exception semantics. The Xbox reservation and console probe await device validation.

The [GUI adapters](Bridge/X86/GuestX86Gui.h) translate basic ANSI and Unicode window classes, creation callbacks, messages and paint structures between i386 and the host compositor. ANSI window titles, control text and TextOutA use the guest code page. SendMessage and SendDlgItemMessage support selected edit, button, list and combo messages, including checked EM_GETSEL output pointers. Private synchronous messages to a registered x86 window on the current thread preserve both guest words. [X86Gallery](GuestApps/Validation/X86Gallery.cpp) checks private callbacks, selection and child text and exercises GDI painting. Mixed ANSI/Unicode class creation, full ANSI character message conversion, arbitrary pointer-bearing messages, resource menus and cross-thread callbacks remain unsupported.

The [PE32 desktop adapters](Bridge/X86/GuestX86Desktop.cpp) translate guest buffers, handles and callbacks before calling shared Bridge services. They cover registry access, file and process operations, dialogs, timers, menus, image lists and selected Shell and COM operations. COM proxies are limited to IUnknown, IShellLinkW and IPersistFile. Interpreted workers have separate stacks and thread state but run cooperatively. Blocking host calls and nested modal loops can delay other workers. Import resolution alone does not verify these behaviors.

The [x86 module loader](Bridge/X86/GuestX86Modules.h) resolves built-in adapters first using the shared API-set mapping. For other dependencies it searches the executable directory and then the guest SysWOW64 directory by DLL filename. It maps PE32 DLLs into the same interpreted address space, relocates colliding images and binds imports by name or ordinal. Each module with static TLS receives a separate slot. Dependencies initialize before their importers and detach in reverse order. The heap uses roughly two thirds of the largest contiguous free range below the stack, leaving room for dynamic DLLs.

GetProcAddress supports direct and forwarded exports by name or ordinal. LoadLibrary and zero-flag LoadLibraryEx can map new modules per session. The linker’s delay thunks remain intact and can request these APIs on first use. Failed initialization rolls back newly added modules and TLS. FreeLibrary currently leaves DLLs resident until process exit. New loads nested inside a dynamic DLL initialization and explicit search paths are unsupported. The loader limits each graph to 256 external images and 64 levels of resolution, with 512 MiB of mapped DLL data shared by static and dynamic dependencies.

The [adapter generator](Tools/Generate-X86Adapters.py) extracts reviewed WINAPI definitions from the existing KERNEL32, USER32 and GDI32 implementations. Run `python Tools/Generate-X86Adapters.py` from Win32Bridge after changing the reviewed list or signatures. Use `--check` to detect stale output. The generated include is checked in and supplies both the import table and typed calls, so Visual Studio builds require no generation step.

The generator supports integer scalars, POINT passed by value and selected pointers to fixed-size structures with identical field offsets on both architectures. Each pointer is validated and copied to aligned temporary storage. Negative layout lengths denote input-only buffers. Positive lengths enable copying back changes after the call. Only use this path for synchronous calls that never retain pointers. The generator supports up to twelve stack words. It marks nullable output pointers explicitly and translates HWND and HDC arguments through the session handle table. Window, DC, bitmap, brush and pen results use the same tokens as manual adapters. Nested pointers, callbacks and architecture-dependent structures need separate ABI handling.

The [x86 message formatter](Bridge/X86/GuestX86Messages.h) reads guest strings and RT_MESSAGETABLE resources. System lookups use FormatMessageW with inserts disabled on the host. The bridge decodes numbered string and 32-bit integer inserts from guest argument arrays or x86 va_list pointers. Allocated results belong to the guest local heap. Dynamic format widths, precision, 64-bit inserts and exact line wrapping remain incomplete. Resource lookup follows the layout used by ReactOS RtlFindMessage in `sdk/lib/rtl/message.c`.

The [x86 startup adapters](Bridge/X86/GuestX86Startup.h) copy the guest CRT's parsed arguments, environment and program path into i386 memory before DLL initialization. Narrow strings use the guest code page. Direct data imports and pointer accessors reference the same 32-bit slots within each CRT. Wildcard expansion delegates to the existing virtual storage implementation.

The [floating-point adapters](Bridge/X86/GuestX86Float.h) translate CRT masks into guest x87 and MXCSR state. Integer conversions distinguish truncation from rounding, with status bits for invalid and inexact conversions. The emulator uses double precision for x87 registers. Extended precision, unmasked floating-point traps and complete arithmetic status reporting remain incomplete. References include the [Microsoft CRT control API](https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/control87-controlfp-control87-2?view=msvc-170) and the ReactOS MSVCRT implementation in `dll/win32/msvcrt/math.c`.

The [x86 CRT text adapters](Bridge/X86/GuestX86Text.h) operate on guest addresses and handle narrow and UTF-16 string search, copy, concatenation, bounded comparisons and integer conversions. The 64-bit integer results use EDX:EAX. Case folding and numeric parsing currently use C-locale rules. Secure variants return errors and update guest errno without invoking host invalid-parameter handlers.

The [x86 heap](Bridge/X86/GuestX86Heap.h) commits pages in guest address space for the process heap and the MSVCRT and UCRT allocators. Each allocator tracks ownership separately. Freed blocks are reusable and committed pages stay resident until process teardown. The CRT adapters use caller-cleaned x86 cdecl frames and cover allocation, memory operations, string lengths and comparisons. The [interpreter bridge](Bridge/X86/GuestX86.cpp) runs initializer arrays and onexit callbacks in guest code. MSVCRT and UCRT keep separate normal and quick exit lists. Caller-owned onexit tables store three guest addresses and execute in reverse order. Full CRT startup, formatted stdio and C++ exceptions remain incomplete.

The [x86 stream adapters](Bridge/X86/GuestX86Streams.h) use the [shared guest CRT backend](Bridge/CRT/X86Io.inl) for standard streams, descriptors, file opening, character and block I/O and seeking. MSVCRT _iob and __iob_func expose 32-byte guest records. Only flags and descriptor numbers are mirrored. The same table serves UCRT stream accessors. Handles returned by _get_osfhandle are borrowed and must be closed through the descriptor or stream. Formatted varargs and directly manipulating CRT stream buffers are not covered.

The [x86 file adapters](Bridge/X86/GuestX86Files.h) use per-session 32-bit tokens for guest storage handles. They support synchronous reads and writes, file size and position, truncation, flushing and console input and output. Session teardown releases remaining open files. Overlapped I/O, security attributes and template handles are unsupported on this path.

Run [Test-X86.ps1](Tools/Test-X86.ps1) from a Visual Studio developer shell with clang-repl to check the isolated CPU, TLS, PE32 and PE32+ readers, relocations, import table and file adapters with simulated storage. [Test-X86Runtime.cpp](Tools/Test-X86Runtime.cpp) runs a synthetic PE32 twice through PrepareX86 and RunX86. It checks recovery from rejected DLL initialization, first-use resolution with a synthetic delay thunk and repeated calls by ordinal. This does not exercise the UWP application lifecycle or audio and console devices.

## Credits and technical references

- The [x86 CPU and block cache](Bridge/X86/Tiramisu/) adapt code from [Tiramisu at d4da7f8](https://github.com/xanstomper/Tiramisu/tree/d4da7f8afd024c68d3fd0941d588af77858e0676/src/trt). Copyright (c) 2026 Tiramisu UWP contributors. The [MIT notice](Bridge/X86/Tiramisu/LICENSE) also ships in the shell package. Win32Bridge supplies its own PE parser, memory commitment policy, import adapters and execution lifecycle.

- [Tiramisu](https://github.com/xanstomper/Tiramisu) by xanstomper and the Tiramisu UWP contributors informed our work on application-local DLL overrides and our review of module routing and [XAudio2 support](https://github.com/xanstomper/Tiramisu/blob/d4da7f8afd024c68d3fd0941d588af77858e0676/src/trt/bridge_audio.cpp). Copyright (c) 2026 Tiramisu UWP contributors. [MIT license](https://github.com/xanstomper/Tiramisu/blob/master/LICENSE).
- [Greenhouse](https://github.com/eanjohnson/greenhouse) by eanjohnson and contributors provided a comparison for import diagnostics and [compatibility reporting by console model](https://github.com/eanjohnson/greenhouse/blob/ecc0acaf615bf69960cc2adf3fa815bd13f294e6/docs/compatibility.md). [GPL version 2](https://github.com/eanjohnson/greenhouse/blob/main/LICENSE).
- The [ReactOS](https://github.com/reactos/reactos) and [Wine](https://gitlab.winehq.org/wine/wine) contributors provided implementation references for Win32 behavior. The export tools also use ReactOS module specifications.
- [AnyPS5](https://github.com/boykopovar/AnyPS5) by boykopovar inspired the compatibility and export map presentation.

The [XAudio2 adapter](Bridge/DirectX/AudioShims.cpp) uses Microsoft Windows SDK interfaces and the host's XAudio2 implementation. The adapter was written for Win32Bridge. It incorporates no source code from Tiramisu or Greenhouse.

## Scope

The primary guest architecture is native x64 PE32+. PE32 i386 support is experimental. Compatibility depends on the host UWP capabilities and on how much of the guest's API behavior is implemented. Guest process and window abstractions live within the bridge. Applications that require kernel drivers, privileged services, or desktop OS integration outside the host's available capabilities are outside the current scope.
