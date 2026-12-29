using System;
using System.IO;
using System.Threading.Tasks;
using Windows.Graphics.Imaging;
using Windows.Security.Cryptography;
using Windows.Security.Cryptography.Core;
using Windows.Storage;
using Windows.UI.Xaml.Media.Imaging;
using System.Runtime.InteropServices.WindowsRuntime;

namespace factoryos_10x_shell.Services.Helpers
{
    internal static class InstalledAppIcon
    {
        internal const int Size = 96;

        // The AUMID survives package updates and distinguishes apps in the same package.
        private static string CachePath(string id)
        {
            var input = CryptographicBuffer.ConvertStringToBinary(id.ToUpperInvariant(), BinaryStringEncoding.Utf8);
            var hash = HashAlgorithmProvider.OpenAlgorithm(HashAlgorithmNames.Sha256).HashData(input);
            return Path.Combine(ApplicationData.Current.LocalCacheFolder.Path,
                "DesktopIcons", CryptographicBuffer.EncodeToHexString(hash) + ".icon");
        }

        internal static async Task<bool> SaveAsync(string id, byte[] bytes)
        {
            if (bytes == null || bytes.Length == 0 || string.IsNullOrEmpty(id) || !id.Contains("!")) return false;
            try
            {
                string path = CachePath(id);
                await Task.Run(() =>
                {
                    Directory.CreateDirectory(Path.GetDirectoryName(path));
                    if (File.Exists(path) && System.Linq.Enumerable.SequenceEqual(File.ReadAllBytes(path), bytes))
                        return;
                    string temp = path + "." + Guid.NewGuid().ToString("N");
                    try
                    {
                        File.WriteAllBytes(temp, bytes);
                        if (File.Exists(path)) File.Replace(temp, path, null);
                        else File.Move(temp, path);
                    }
                    finally { File.Delete(temp); }
                });
                return true;
            }
            catch (Exception error)
            {
                ShellDiagnostics.RecordException("Saving desktop icon", error);
                return false;
            }
        }

        internal static async Task<WriteableBitmap> RestoreAsync(string id)
        {
            if (string.IsNullOrEmpty(id) || !id.Contains("!")) return null;
            string path = CachePath(id);
            var bytes = await Task.Run(() => File.Exists(path) ? File.ReadAllBytes(path) : null);
            return bytes == null ? null : await DecodeAsync(bytes);
        }

        internal static async Task<WriteableBitmap> DecodeAsync(byte[] bytes)
        {
            using (var stream = new MemoryStream(bytes).AsRandomAccessStream())
            {
                var decoder = await BitmapDecoder.CreateAsync(stream);
                double scale = Math.Min(1d, (double)Size / Math.Max(decoder.PixelWidth, decoder.PixelHeight));
                int width = Math.Max(1, (int)Math.Round(decoder.PixelWidth * scale));
                int height = Math.Max(1, (int)Math.Round(decoder.PixelHeight * scale));
                var pixels = await decoder.GetPixelDataAsync(BitmapPixelFormat.Bgra8, BitmapAlphaMode.Premultiplied,
                    new BitmapTransform { ScaledWidth = (uint)width, ScaledHeight = (uint)height },
                    ExifOrientationMode.IgnoreExifOrientation, ColorManagementMode.DoNotColorManage);
                byte[] data = pixels.DetachPixelData();
                // Tile artwork often embeds a small glyph in a transparent square.
                int left = width, top = height, right = -1, bottom = -1;
                for (int y = 0; y < height; y++)
                {
                    for (int x = 0; x < width; x++)
                    {
                        if (data[(y * width + x) * 4 + 3] == 0) continue;
                        left = Math.Min(left, x);
                        right = Math.Max(right, x);
                        top = Math.Min(top, y);
                        bottom = Math.Max(bottom, y);
                    }
                }
                if (right < left) throw new InvalidDataException("Empty app icon.");
                var icon = new WriteableBitmap(right - left + 1, bottom - top + 1);
                using (var output = icon.PixelBuffer.AsStream())
                    for (int y = top; y <= bottom; y++)
                        output.Write(data, (y * width + left) * 4, icon.PixelWidth * 4);
                icon.Invalidate();
                return icon;
            }
        }
    }
}
