# Xbox validation suite

X86Validation exit code 9 indicates a failure in a generated scalar adapter. The checks cover signed MulDiv arguments and return value, last-error preservation and the UTF-8 code page.

Exit code 10 checks generated fixed-layout adapters with performance counters and a UTC conversion from SYSTEMTIME to FILETIME and back.

The Win32 target X86Gallery.exe exercises Unicode window creation, child controls, keyboard input and GDI. Type in the edit field and click **Apply text**. The colored panel should display the new text. **Change color** switches between teal and purple. Resize the window and close it. Check X86Gallery.log in the guest temporary directory for events and errors.

Open `C:\Windows\test_apps` in Desktop Mode Files. The LiberNT probes run
automatically. The interactive graphical apps use buttons. In ConsoleValidation, enter the test
number and press Enter. GraphicsContracts opens a renderer for the selected
case. Resize the window during rendering, use Space for first-frame tests,
and press Escape to return to test selection.

| Executable | Coverage |
| --- | --- |
| `X86Validation.exe` | PE32 console startup without CRT initialization, static and dynamic TLS, arithmetic, stdcall and cdecl imports, command lines, last error and standard output. Expect `PE32 x86 PASS` and exit code 0. Code 1 indicates a general contract failure, 2 a console write failure, 3 a process heap failure, 4 an MSVCRT failure, 5 a UCRT failure and 6 a temporary file failure (create, write, flush, seek, read, truncate, close and delete). The UCRT check requires ucrtbase.dll on native Windows. |
| `CrtValidation.exe` | Dynamic CRT, aligned heap and realloc, format/scan, binary stdio, locale and Unicode, thread-local errno, RTTI, unwind and `exception_ptr`. Uses MSVC's FH3 exception format. |
| `SystemValidation.exe` | Five hybrid checks cover geometry, events, semaphore consumption, atomic waits, private views, shared writes and duplicate file cursors. Also covers registry, COM, Automation, memory, environment and separate XAudio2 2.8 and 2.9 playback checks. Use Previous and Next to switch pages. Each audio check submits a quiet 250 ms tone and verifies engine passes, guest process and thread identity, buffer context, event signaling and queue drain. Confirm audible output separately. |
| `LiberNTGraphics\LiberNTGraphics.exe` | Optional x64 bundle. Checks USER32 and GDI32 routing, drawing, paths, window painting and destruction. The preview shows the raster result for up to 1.5 seconds. Check LiberNTGraphics.log for all three results after automatic exit. |
| `LiberNTCombined\LiberNTControls.exe` | Optional x64 bundle. Checks providers, ListView and Header class procedures, delayed image list creation, MMIO, desktop, regions, indexed DIBs, notifications, custom draw, label editing and recreation. Exits automatically. Keep each bundle with its DLLs and profile. See [hybrid build instructions](../../Hybrid-NT-x64.md). |
| `ConsoleValidation.exe` | Cell access when exported, input mode, colors, VT sequences and Unicode through Desktop Mode Terminal. |
| `Win32Gallery.exe` | Edit, buttons, combo, progress, tabs, tree, ListView, context menus, GDI primitives and DIBs, resource dialog, property-sheet contracts and file picker. |
| `FileHandleContracts.exe` | File metadata, rename, replacement, locks, mapping and copy-on-write, overlapped and NT I/O, completion ports, loader exports, synchronization and child-process lifecycle. |
| `GraphicsContracts.exe` | D3D11/12 and DXGI presentation, resize, legacy swap chain, first-frame handoff, pipeline and readback, COM identities, sharing, GPU events and D3D11On12. |

In Win32Gallery, use **Repaint / change color** in the GDI scene to toggle the
shapes between blue and orange. The scene displays its client size and paint
count. **Property sheet assertions** and **Paint assertions** run separately.

| Gallery scene | What to try |
| --- | --- |
| **Lists, tree, tabs and context menu** | Expand the tree, switch tabs, edit a ListView label, and select a context-menu command. |
| **Inputs and buttons** | Edit multiline, password and combo fields, select multiple list rows, switch radio buttons, cycle the three-state checkbox, and drag the scrollbar. |
| **Sliders, dates and specialized input** | Move the trackbar to change the progress bar, use the up-down buddy, and edit the calendar, date, IP address and hotkey. |
| **Toolbar, header and status bar** | Drag the rebar gripper or a header, click a toolbar button or SysLink to change the status bar, select a ComboBoxEx item, and hover for the tooltip. |
| **Virtual ListView** | Scroll or jump to the last row of 10,000 callback-backed rows. The log records the first text request. |

The gallery requests Common Controls v6. A control whose window creation fails
is labeled **Unavailable** and logged with its class name and error code.
References include the [Microsoft Common Control Samples](https://learn.microsoft.com/en-us/cpp/mfc/common-control-sample-list?view=msvc-170),
[Rebar Sample](https://learn.microsoft.com/en-us/windows/win32/controls/rebar-sample), and
[Virtual ListView Sample](https://learn.microsoft.com/en-us/windows/win32/controls/vlistvw-sample).

App logs are UTF-8 and append to `C:\Windows\test_apps\logs\<app>.log`.
`BEGIN` records the selected test before execution. `PASS` and `FAIL` report
assertion outcomes. `MANUAL` means visual or interactive inspection is required.
`SKIP` means the optional contract is unavailable. `READY`, `EVENT` and `END`
report graphics initialization, observations and closure. File-contract failures
report the source line in hexadecimal. Collect the relevant app log alongside
the Runtime and imports logs from LocalState. An app that fails import binding
before entry has only the Runtime and imports logs.

The shell package places the staged executables under
`GuestRuntimeDefaults\Windows\test_apps`. The standard provisioning step seeds
`LocalState\drive_c\Windows\test_apps` and retains existing files. On desktop
Windows, the executables use `%TEMP%` for logs when the guest path is absent.

`Build-And-Stage.ps1` rebuilds the six Release x64 executables, the Win32 x86 probe and its companion DLL with Visual Studio
2022 and copies them to `GuestApps\Staged\TestApps` for the next shell package.

Keep `X86Dependency.dll` and `X86DependencyLate.dll` beside `X86Validation.exe`. The loader must bind a named export and an ordinal-only export, run the DLL entry point and resolve the DLL's own KERNEL32 import. Exit code 7 indicates that the module handle, process ID or export lookup check failed. A missing static dependency prevents startup before the test can report an exit code. Exit code 8 covers an absent optional library, dynamic loading of the second copy, independent module state and a forwarded KERNEL32 export. Provisioning preserves older copies, so check all three files when retesting an existing installation.

### Diagnostic stub validation

Build `Validation.vcxproj` with `/p:ValidationApp=DiagnosticStubValidation /p:Configuration=Release /p:Platform=x64` and open the resulting executable in Files on an Xbox running the Bridge Release x64. The main window confirms that a PE can bind a diagnostic import without calling it. **Call static import in child** runs a second instance that invokes the import before creating its own window. In the Bridge, the child should exit with `STATUS_NOT_IMPLEMENTED` while the main window remains responsive. The Runtime log should show `STUB CALL: pid=<id> kernel32.dll!GetActiveProcessorGroupCount ordinal=369`. Native Windows takes the real API path and exits successfully.
