# Desktop library reuse on x64

This review compares the current Bridge with [Everettjf's PocketNT](https://github.com/everettjf/PocketNT) on its main branch. The Windows 7 dependency measurements use the local W7PE System32 files. The PocketNT implementation targets Windows on ARM and its private layouts are version-specific. No PocketNT source was copied.

## Ownership boundaries

| State | PocketNT | Win32Bridge today |
| --- | --- | --- |
| Process loader | Constructs Windows process state and transfers startup to guest ntdll | Maps the guest image in the existing UWP process and binds its imports |
| GUI thread | Maintains Windows client thread information and kernel callbacks | Dispatches guest procedures through GuestWindowManager |
| Window | Publishes shared desktop objects and USER handle entries readable by user32 | Allocates tokens in a process-aware C++ window map |
| Graphics | Publishes GDI handles, object attributes and DC state readable by gdi32 | MiniGDI maps its handles to C++ objects and surfaces |
| Presentation | Session host composes top-level surfaces and routes input | DesktopMode owns host windows and presents guest surfaces |

The control library is a useful first boundary because it asks for services through Win32 calls. An original USER32 or GDI32 also reads internal process and session data directly. A successful export lookup alone cannot implement those reads.

## What the code requires

1. PocketNT prepares the Windows process environment before the guest loader starts. The Bridge's RuntimeImage uses host TLS and its guest module registry supplies module identity. A second system runtime would need a consistent view of loader state, thread initialization and callbacks across every participating module. [Boot](https://github.com/everettjf/PocketNT/blob/main/kernel/src/boot.cpp) · [Architecture](https://github.com/everettjf/PocketNT/blob/main/docs/architecture.md) · [RuntimeImage](Bridge/RuntimeImage.cpp)
2. USER initialization publishes desktop memory, handle entries, system objects and per-thread client information. Window creation then makes class and window records visible to the client library. A guest HWND from the Bridge currently identifies a WindowRecord in the Bridge, with no equivalent shared Windows representation. [Shared state](https://github.com/everettjf/PocketNT/blob/main/kernel/src/win32k/shared.cpp) · [Threads](https://github.com/everettjf/PocketNT/blob/main/kernel/src/win32k/thread.cpp) · [Classes](https://github.com/everettjf/PocketNT/blob/main/kernel/src/win32k/class.cpp) · [GuestWindow](Bridge/GuestWindow.cpp)
3. A synchronous message can reenter USER32, change focus and destroy the receiving window. PocketNT saves and restores the callback window state around dispatch. Default processing is split between the Windows library and the service implementation. The Bridge should test nested delivery, destruction during notifications and thread affinity at this boundary. [Messages](https://github.com/everettjf/PocketNT/blob/main/kernel/src/win32k/message.cpp) · [Default processing](https://github.com/everettjf/PocketNT/blob/main/kernel/src/win32k/defwnd.cpp)
4. GDI32 reads object types, reuse information and attributes from a shared table. Coordinate transforms and DC changes can affect both client and service state. MiniGDI currently owns that state. Host drawing can be evaluated on a private memory surface whose owner also creates every selected object. Mixing guest and host DCs would break object identity and lifetime. [GDI objects](https://github.com/everettjf/PocketNT/blob/main/kernel/src/win32k/gdi.hpp) · [DCs](https://github.com/everettjf/PocketNT/blob/main/kernel/src/win32k/dc.cpp) · [MiniGDI](Bridge/GDI/MiniGdi.cpp)
5. Update regions, clipping, nonclient paint and composition remain necessary even with original client libraries. Keep DesktopMode's final presentation path. Check invalidation during paint, child overlap, resize and dirty-region propagation independently. [Painting](https://github.com/everettjf/PocketNT/blob/main/kernel/src/win32k/paint.cpp) · [Session host](https://github.com/everettjf/PocketNT/blob/main/kernel/src/win32k/host.cpp)

## Windows 7 comparison

The local x64 USER32 import descriptors contain 114 GDI32 entries and GDI32 has 11 USER32 entries including GetDC, ReleaseDC and UserRealizePalette. The counts combine ordinary and delay imports. Both images contain direct system calls in their executable code. Neither imports win32u.dll. The Windows 11 split described by PocketNT therefore cannot be assumed for NT 6.1. Use Windows 7 as the application contract and record the precise OS build separately for each internal ABI experiment.

## Decision and validation

* **Current integration target** — run original or compatible high-level DLLs over the virtual USER32 and GDI32 interfaces. The LiberNT v5 ListView probe has passed with native Windows services. Verify the same provider path and text round trip inside the Bridge, then child Header ownership, WM_NOTIFY reentry, image lists, custom draw, resize and destruction. Keep related controls and image-list handles with one provider for the lifetime of a session.
* **Independent experiment** — evaluate host-owned offscreen rendering only where the device exposes working APIs. Require pixel comparison, clipping, text metrics, alpha, resource cleanup and repeatability on Xbox before enabling a backend. Keep input, window identity and presentation under DesktopMode.
* **Research boundary** — full original USER32 and GDI32 together require an isolated guest process environment and compatible window-manager services. Treat this as a separate runtime design until a single version can initialize, create and destroy a window, tolerate reentry, draw through a DC and present a frame. The current in-process loader has no demonstrated implementation of that environment.

The source review and local PE inspection do not establish Xbox support for original system DLLs. No device result is claimed.
