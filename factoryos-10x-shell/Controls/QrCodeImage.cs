using QRCoder;
using System.Runtime.InteropServices.WindowsRuntime;
using Windows.UI.Xaml.Automation;
using Windows.UI.Xaml.Media.Imaging;
using Windows.UI.Xaml;
using Windows.UI.Xaml.Controls;

namespace factoryos_10x_shell.Controls
{
    internal static class QrCodeImage
    {
        private static QRCodeData Generate(string url)
        {
            using (var generator = new QRCodeGenerator())
                return generator.CreateQrCode(url, QRCodeGenerator.ECCLevel.M);
        }

        internal static string GetModules(string url)
        {
            using (var code = Generate(url))
            {
                int size = code.ModuleMatrix.Count;
                var bits = new System.Text.StringBuilder(size * size);
                foreach (var row in code.ModuleMatrix)
                    for (int x = 0; x < size; x++)
                        bits.Append(row[x] ? '1' : '0');
                return bits.ToString();
            }
        }

        internal static Image Create(string url, string accessibleName, int moduleSize = 5)
        {
            using (var code = Generate(url))
            {
                // Include the quiet zone and draw each module at an integer size.
                int size = code.ModuleMatrix.Count * moduleSize;
                var pixels = new byte[size * size * 4];
                int offset = 0;
                for (int y = 0; y < size; y++)
                {
                    var row = code.ModuleMatrix[y / moduleSize];
                    for (int x = 0; x < size; x++)
                    {
                        byte value = row[x / moduleSize] ? (byte)0 : (byte)255;
                        pixels[offset++] = value;
                        pixels[offset++] = value;
                        pixels[offset++] = value;
                        pixels[offset++] = 255;
                    }
                }
                var bitmap = new WriteableBitmap(size, size);
                using (var stream = bitmap.PixelBuffer.AsStream())
                    stream.Write(pixels, 0, pixels.Length);
                bitmap.Invalidate();
                var image = new Image { Source = bitmap, Width = size, Height = size,
                    HorizontalAlignment = HorizontalAlignment.Center };
                AutomationProperties.SetName(image, accessibleName);
                return image;
            }
        }
    }
}
