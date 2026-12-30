// Exercise the Bridge DC implementation independently of host USER32.
#include "Bridge/GDI/MiniGdi.h"
#include <cstdio>

using namespace Win32Bridge::Bridge::MiniGdi;
#define CHECK(test) do { if (!(test)) { std::printf("FAIL %d %s\n", __LINE__, #test); return 1; } } while (0)

int main()
{
    GdiContext gdi;
    Surface target(5, 2);
    const auto dest = gdi.CreateDc(&target);
    const auto source = gdi.CreateMemoryDc();
    const auto area = SubtractRegion(RectRegion({0, 0, 5, 2}), RectRegion({1, 0, 4, 1}));
    CHECK(area.Contains({0, 0}) && !area.Contains({2, 0}) && area.Contains({2, 1}));
    const int saved = gdi.SaveDc(dest);
    CHECK(saved && gdi.SetWindowClip(dest, {area, true}));
    CHECK(gdi.ResetClip(dest) && gdi.RestoreDc(dest, saved));
    for (unsigned depth : {1u, 4u, 8u})
    for (int height : {-2, 2})
    {
        BitmapFormat format;
        format.bitsPerPixel = depth;
        format.dibHeight = height;
        const auto bitmap = gdi.CreateBitmap(5, 2, Transparent, format);
        auto* surface = gdi.GetBitmapSurface(bitmap);
        Color colors[] = {OpaqueBlack, MakeColor(255, 0, 0)};
        CHECK(surface && surface->Indexed().Create(5, 2, depth, colors, 2, surface->Data()));
        CHECK(gdi.SelectBitmap(source, bitmap));
        const int y = height > 0 ? 1 : 0;
        auto* data = surface->Indexed().Bits();
        data[0] = static_cast<unsigned char>(1u << (8 - depth));
        Color read{};
        CHECK(gdi.GetPixel(source, {0, y}, &read) && read == colors[1]);
        const auto blue = MakeColor(0, 0, 255);
        CHECK(gdi.GetSurface(source)->Indexed().SetColors(1, &blue, 1, surface->Data()) == 1);
        CHECK(gdi.SetPixelV(source, {0, 1 - y}, blue));
        gdi.FlushIndexedDibs();
        CHECK(data[0] == data[surface->Indexed().Pitch()]);
        target.Clear(OpaqueWhite);
        CHECK(gdi.BitBlt(dest, {0, 0}, source, {0, 0}, {5, 2}));
        CHECK(*target.PixelAt(0, 0) == blue && *target.PixelAt(0, 1) == blue);
        CHECK(*target.PixelAt(2, 0) == OpaqueWhite && *target.PixelAt(2, 1) == OpaqueBlack);
        CHECK(gdi.SelectBitmap(source, InvalidObject));
        CHECK(gdi.DeleteObject(bitmap));
    }
    CHECK(gdi.SetWindowClip(dest, {}));
    CHECK(gdi.SetPixelV(dest, {2, 0}, OpaqueBlack) && *target.PixelAt(2, 0) == OpaqueBlack);
    CHECK(gdi.DestroyDc(source) && gdi.DestroyDc(dest));
    std::puts("PASS MiniGdi indexed DC, both orientations, palette, clip holes, BitBlt and teardown");
}
