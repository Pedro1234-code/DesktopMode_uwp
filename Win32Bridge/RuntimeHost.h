#pragma once

#include <windows.foundation.h>
#include <windows.storage.h>

namespace Win32Bridge
{
    public ref class HostWindowResult sealed
    {
    internal:
        HostWindowResult(Platform::String^ summary, int width, int height,
            Platform::Array<unsigned char>^ pixels)
            : m_summary(summary), m_width(width), m_height(height), m_pixels(pixels) {}
    public:
        property Platform::String^ Summary { Platform::String^ get() { return m_summary; } }
        property int Width { int get() { return m_width; } }
        property int Height { int get() { return m_height; } }
        Platform::Array<unsigned char>^ GetPixels() { return m_pixels; }
    private:
        Platform::String^ m_summary;
        int m_width;
        int m_height;
        Platform::Array<unsigned char>^ m_pixels;
    };

    // Public, UI-independent entry point consumed by CoreShell.  Guest
    // sessions and their presentation surface will be layered on this host.
    public ref class RuntimeHost sealed
    {
    public:
        RuntimeHost();

        static Windows::Foundation::IAsyncOperation<HostWindowResult^>^ RunHostWindowProbeAsync();

        property Platform::String^ DriveRootName
        {
            Platform::String^ get();
        }

        property Platform::String^ RuntimeLogFileName
        {
            Platform::String^ get();
        }

        Windows::Foundation::IAsyncOperation<Windows::Storage::StorageFolder^>^
            EnsureDriveRootAsync();
    };
}
