using System;
using System.Threading.Tasks;
using Windows.UI.Xaml;
using Windows.UI.Xaml.Controls;

namespace factoryos_10x_shell.Controls
{
    internal static class LoopbackHelp
    {
        internal const string Guide = "https://github.com/Pedro1234-code/DesktopMode_uwp/blob/main/LOOPBACK.md";
        private static bool showing;

        internal static string Instructions => ShellText.Get("Enable Xbox Device Portal in Dev Home and follow the instructions to allow loopback access for Desktop Mode. Then try again.");

        internal static void AddInstructions(StackPanel panel)
        {
            try
            {
                panel.Children.Add(QrCodeImage.Create(Guide, ShellText.Get("QR code for loopback instructions") + " " + Guide));
                panel.Children.Add(new TextBlock { Text = ShellText.Get("Scan this on your phone for the instructions"),
                    TextAlignment = TextAlignment.Center, TextWrapping = TextWrapping.Wrap });
            }
            catch (Exception)
            {
                panel.Children.Add(new TextBlock { Text = Guide, IsTextSelectionEnabled = true,
                    TextWrapping = TextWrapping.Wrap });
            }
        }

        internal static async Task ShowAsync()
        {
            if (showing) return;
            showing = true;
            try
            {
                var panel = new StackPanel { Spacing = 12, MaxWidth = 360 };
                panel.Children.Add(new TextBlock {
                    Text = ShellText.Get("Could not connect to localhost") + ". " + Instructions,
                    TextWrapping = TextWrapping.Wrap });
                AddInstructions(panel);
                var dialog = new ContentDialog {
                    Title = ShellText.Get("Set up loopback access"),
                    Content = new ScrollViewer { Content = panel },
                    CloseButtonText = ShellText.Get("Close") };
                await dialog.ShowAsync();
            }
            catch (Exception error)
            {
                Services.Helpers.ShellDiagnostics.WriteDebug("Loopback dialog failed " + error.HResult);
            }
            finally { showing = false; }
        }
    }
}
