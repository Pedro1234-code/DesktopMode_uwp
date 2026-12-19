using System;
using Windows.Security.Cryptography;
using Windows.Security.Cryptography.Core;
using Windows.Storage;
using Windows.Storage.Streams;
using Windows.UI.Xaml.Media;
using Windows.UI.Xaml.Media.Imaging;
using Windows.Graphics.Imaging;
using System.Threading.Tasks;

namespace factoryos_10x_shell
{
    internal static class LocalProfile
    {
        internal const string Key = "DesktopMode.LocalProfile";

        internal static bool Exists => ApplicationData.Current.LocalSettings.Values.ContainsKey(Key);
        internal static ApplicationDataCompositeValue Current =>
            ApplicationData.Current.LocalSettings.Values[Key] as ApplicationDataCompositeValue;
        internal static event Action Changed;

        internal static bool PasswordDisabled(ApplicationDataCompositeValue profile) =>
            profile?["PasswordDisabled"] is bool disabled && disabled;

        internal static void Save(ApplicationDataCompositeValue profile)
        {
            ApplicationData.Current.LocalSettings.Values[Key] = profile;
            Changed?.Invoke();
        }

        private const string PhotoFile = "DesktopModeProfile.png";

        internal static ImageBrush Photo()
        {
            if (!(ApplicationData.Current.LocalSettings.Values[PhotoFile] is bool hasPhoto && hasPhoto))
                return null;
            var image = new BitmapImage
            {
                CreateOptions = BitmapCreateOptions.IgnoreImageCache,
                UriSource = new Uri("ms-appdata:///local/" + PhotoFile)
            };
            return new ImageBrush { ImageSource = image, Stretch = Stretch.UniformToFill };
        }

        internal static async Task SetPhotoAsync(StorageFile file)
        {
            using (var input = await file.OpenReadAsync())
            {
                var decoder = await BitmapDecoder.CreateAsync(input);
                if (decoder.DecoderInformation.CodecId != BitmapDecoder.PngDecoderId)
                    throw new ArgumentException("Expected PNG");
                uint side = Math.Min(decoder.PixelWidth, decoder.PixelHeight);
                uint size = Math.Min(side, 512u);
                uint width = (uint)(decoder.PixelWidth * (long)size / side);
                uint height = (uint)(decoder.PixelHeight * (long)size / side);
                var transform = new BitmapTransform
                {
                    ScaledWidth = width,
                    ScaledHeight = height,
                    Bounds = new BitmapBounds
                    {
                        X = (width - size) / 2, Y = (height - size) / 2,
                        Width = size, Height = size
                    }
                };
                using (var bitmap = await decoder.GetSoftwareBitmapAsync(BitmapPixelFormat.Bgra8,
                    BitmapAlphaMode.Premultiplied, transform, ExifOrientationMode.IgnoreExifOrientation,
                    ColorManagementMode.ColorManageToSRgb))
                {
                    var folder = ApplicationData.Current.LocalFolder;
                    var temp = await folder.CreateFileAsync(PhotoFile + ".tmp", CreationCollisionOption.ReplaceExisting);
                    using (var output = await temp.OpenAsync(FileAccessMode.ReadWrite))
                    {
                        var encoder = await BitmapEncoder.CreateAsync(BitmapEncoder.PngEncoderId, output);
                        encoder.SetSoftwareBitmap(bitmap);
                        await encoder.FlushAsync();
                    }
                    await temp.RenameAsync(PhotoFile, NameCollisionOption.ReplaceExisting);
                }
            }
            ApplicationData.Current.LocalSettings.Values[PhotoFile] = true;
            Changed?.Invoke();
        }

        internal static ApplicationDataCompositeValue Create(string name, string password)
        {
            const uint iterations = 600000;
            var salt = CryptographicBuffer.GenerateRandom(16);
            var verifier = Derive(password, salt, iterations);
            return new ApplicationDataCompositeValue
            {
                ["Name"] = name,
                ["Algorithm"] = "PBKDF2-SHA256",
                ["Iterations"] = iterations,
                ["Salt"] = CryptographicBuffer.EncodeToBase64String(salt),
                ["Verifier"] = CryptographicBuffer.EncodeToBase64String(verifier)
            };
        }

        private static IBuffer Derive(string password, IBuffer salt, uint iterations)
        {
            var provider = KeyDerivationAlgorithmProvider.OpenAlgorithm(KeyDerivationAlgorithmNames.Pbkdf2Sha256);
            var key = provider.CreateKey(CryptographicBuffer.ConvertStringToBinary(password, BinaryStringEncoding.Utf8));
            var parameters = KeyDerivationParameters.BuildForPbkdf2(salt, iterations);
            return CryptographicEngine.DeriveKeyMaterial(key, parameters, 32);
        }

        internal static bool Verify(ApplicationDataCompositeValue profile, string password)
        {
            if ((string)profile["Algorithm"] != "PBKDF2-SHA256" || (uint)profile["Iterations"] != 600000)
                throw new InvalidOperationException("Unsupported Desktop Mode profile format.");

            var salt = CryptographicBuffer.DecodeFromBase64String((string)profile["Salt"]);
            var expected = CryptographicBuffer.DecodeFromBase64String((string)profile["Verifier"]);
            var actual = Derive(password, salt, (uint)profile["Iterations"]);
            return CryptographicBuffer.Compare(actual, expected);
        }
    }
}
