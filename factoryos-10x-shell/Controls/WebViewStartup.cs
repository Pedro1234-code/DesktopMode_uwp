using System;
using System.Threading;
using System.Threading.Tasks;
using Windows.UI.Xaml;
using Microsoft.UI.Xaml.Controls;

namespace factoryos_10x_shell.Controls
{
    internal static class WebViewStartup
    {
        // Keep the WinUI control on its owning dispatcher throughout startup.
        internal static async Task InitializeAsync(WebView2 view, CancellationToken token)
        {
            await WaitForLayoutAsync(view, token);
            token.ThrowIfCancellationRequested();
            if (view.CoreWebView2 == null)
                await view.EnsureCoreWebView2Async();
            token.ThrowIfCancellationRequested();
            // The host can be removed and reattached while the runtime starts.
            await WaitForLayoutAsync(view, token);
            token.ThrowIfCancellationRequested();
            if (view.CoreWebView2 == null)
                throw new InvalidOperationException("WebView2 did not create a browser core.");
        }

        private static async Task WaitForLayoutAsync(WebView2 view, CancellationToken token)
        {
            while (!view.IsLoaded || view.ActualWidth <= 0 || view.ActualHeight <= 0)
            {
                token.ThrowIfCancellationRequested();
                await WaitForLayoutChangeAsync(view, token);
            }
        }

        private static async Task WaitForLayoutChangeAsync(WebView2 view, CancellationToken token)
        {
            var ready = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
            void CheckLayout()
            {
                if (view.IsLoaded && view.ActualWidth > 0 && view.ActualHeight > 0)
                    ready.TrySetResult(true);
            }
            void Loaded(object sender, RoutedEventArgs args) => CheckLayout();
            void Resized(object sender, SizeChangedEventArgs args) => CheckLayout();

            view.Loaded += Loaded;
            view.SizeChanged += Resized;
            try
            {
                using (token.Register(() => ready.TrySetCanceled()))
                {
                    CheckLayout();
                    await ready.Task;
                }
            }
            finally
            {
                view.Loaded -= Loaded;
                view.SizeChanged -= Resized;
            }

        }
    }
}
