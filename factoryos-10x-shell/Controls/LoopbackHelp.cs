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

        internal static void AddInstructions(StackPanel panel)
        {
            try
            {
                panel.Children.Add(QrCodeImage.Create(Guide, "Loopback instructions " + Guide));
                panel.Children.Add(new TextBlock { Text = "Scan this on your phone for the instructions",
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
                    Text = "Desktop Mode could not reach Xbox Device Portal on localhost. Follow the instructions to enable loopback access so Desktop Mode can install apps, then try again.",
                    TextWrapping = TextWrapping.Wrap });
                AddInstructions(panel);
                var dialog = new ContentDialog {
                    Title = "Set up loopback access",
                    Content = new ScrollViewer { Content = panel },
                    CloseButtonText = "Close" };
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
