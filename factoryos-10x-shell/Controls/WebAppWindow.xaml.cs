using factoryos_10x_shell.Library.Models.InternalData;
using factoryos_10x_shell.Library.Services.WebApps;
using factoryos_10x_shell.Library.Services.Input;
using Microsoft.Extensions.DependencyInjection;
using Newtonsoft.Json;
using Edge = Microsoft.Web.WebView2.Core;
using System;
using Windows.Foundation;
using Windows.Gaming.Input;
using Windows.System.Profile;
using Windows.UI.Xaml;
using Windows.UI.Xaml.Controls;
using Windows.UI.Xaml.Input;
using Windows.UI.Xaml.Media;
using Windows.UI.ViewManagement;
using System.Threading.Tasks;

namespace factoryos_10x_shell.Controls
{
    public sealed partial class WebAppWindow : UserControl
    {
        private static readonly double s_pointerScale =
            string.Equals(AnalyticsInfo.VersionInfo.DeviceFamily, "Windows.Xbox", StringComparison.OrdinalIgnoreCase) ? 0.75 : 1.0;
        private IWindowManagerService m_windowManager;
        private IWebAppService m_webAppService;
        private IMouseInputService m_mouseInput;
        private WebAppWindowModel m_window;
        private Point m_dragStart;
        private double m_startLeft;
        private double m_startTop;
        private bool m_dragging;
        private Point m_resizeStart;
        private double m_startWidth;
        private double m_startHeight;
        private WindowResizeCorner m_resizeCorner;
        private bool m_resizing;
        private bool m_webViewClosed;
        private bool m_runtimeInitialized;
        private bool m_isLoaded;
        private bool m_initializingBrowser;
        private bool m_mouseSubscribed;
        private WebAppWindowModel m_navigatedWindow;
        private System.Threading.CancellationTokenSource m_edgeStartup;
        private readonly DispatcherTimer m_browserWatchdog = new DispatcherTimer();
        private string m_browserStage;
        private bool m_browserStartupFailed;
        private bool m_loggedBrowserPlatform;
        private InputPane m_edgePane;
        private Microsoft.UI.Xaml.Controls.WebView2 Browser;
        private Microsoft.Web.WebView2.Core.CoreWebView2 m_edgeCore;
        private Action m_detachEdge;
        private bool m_recreatedSilentCore;
        private bool m_waitingForStart;
        private bool m_loggedFirstPress;
        private bool m_rendererStalled;
        private Task<bool> m_responseProbe;
        private ulong m_navigationId;

        // Bind callbacks to the actual subscription, independent of the projected
        // sender object. Late events from a closed controller cannot affect its successor.
        private void AttachEdge(Edge.CoreWebView2 core)
        {
            void Failed(Edge.CoreWebView2 _, Edge.CoreWebView2ProcessFailedEventArgs e) => Browser_ProcessFailed(core, e);
            void Starting(Edge.CoreWebView2 _, Edge.CoreWebView2NavigationStartingEventArgs e) => Browser_NavigationStarting(core, e);
            void Loading(Edge.CoreWebView2 _, Edge.CoreWebView2ContentLoadingEventArgs e) => Browser_ContentLoading(core, e);
            void Ready(Edge.CoreWebView2 _, Edge.CoreWebView2DOMContentLoadedEventArgs e) => Browser_DomReady(core, e);
            void Completed(Edge.CoreWebView2 _, Edge.CoreWebView2NavigationCompletedEventArgs e) => Browser_NavigationCompleted(core, e);
            m_detachEdge = () =>
            {
                core.ProcessFailed -= Failed;
                core.NavigationStarting -= Starting;
                core.ContentLoading -= Loading;
                core.DOMContentLoaded -= Ready;
                core.NavigationCompleted -= Completed;
            };
            core.ProcessFailed += Failed;
            core.NavigationStarting += Starting;
            core.ContentLoading += Loading;
            core.DOMContentLoaded += Ready;
            core.NavigationCompleted += Completed;
        }

        private void ArmStartup(bool waitingForStart)
        {
            m_waitingForStart = waitingForStart;
            m_browserWatchdog.Stop();
            m_browserWatchdog.Interval = TimeSpan.FromSeconds(waitingForStart ? 15 : 60);
            WatchStartup();
        }
        private bool m_initialNavigation;
        private bool m_retriedNavigation;
        private bool m_errorDocument;
        private bool m_documentReady;
        private DateTimeOffset m_lastProcessRestart;
        private bool m_activationRetried;
        private StrawfoxAppView m_strawfoxView;

        public WebAppWindow()
        {
            InitializeComponent();
            DataContextChanged += WebAppWindow_DataContextChanged;
            Loaded += WebAppWindow_Loaded;
            Unloaded += WebAppWindow_Unloaded;

            m_browserWatchdog.Interval = TimeSpan.FromSeconds(60);
            m_browserWatchdog.Tick += BrowserWatchdog_Tick;
            TryInitializeRuntimeServices();
        }

        private void WebAppWindow_Loaded(object sender, RoutedEventArgs e)
        {
            // XAML can deliver a queued Loaded after the element was removed.
            if (!IsLoaded || m_webViewClosed) return;
            // The XAML designer creates this control before App.ServiceProvider exists.
            // Resolve runtime-only services after the control has entered the visual tree.
            TryInitializeRuntimeServices();
            m_isLoaded = true;
            if (Browser != null) SubscribeEdgePane();
            SubscribeMouse();
            if (m_window == null && DataContext is WebAppWindowModel window)
            {
                m_window = window;
                Width = window.Width;
                Height = window.Height;
                window.PropertyChanged += Window_PropertyChanged;
            }
            ResumeEdgeStartup();
            LogBrowserFailure("view loaded; size=" + ActualWidth + "x" + ActualHeight);
            _ = EnsureBrowserAsync();
        }

        private void EnsureEdgeControl()
        {
            if (Browser != null) return;
            Browser = new Microsoft.UI.Xaml.Controls.WebView2();
            m_loggedFirstPress = false;
            Browser.IsHitTestVisible = false;
            // WebView2 handles presses internally. Observe them without taking capture.
            Browser.AddHandler(UIElement.PointerPressedEvent, new PointerEventHandler(Browser_PointerPressed), true);
            Browser.CoreWebView2Initialized += Browser_CoreWebView2Initialized;
            Browser.GotFocus += EdgeGotFocus;
            Browser.LostFocus += EdgeLostFocus;
            BrowserContainer.Content = Browser;
            SubscribeEdgePane();
        }

        private void EnsureStrawfoxControl()
        {
            if (m_strawfoxView != null) return;
            ReleaseEdgeControl();
            m_strawfoxView = new StrawfoxAppView(m_window, m_windowManager);
            m_strawfoxView.Failed += error => {
                ShowBrowserError(ShellText.Get("Strawfox could not open this app window.") + " " + error.Message);
                LogBrowserFailure($"Strawfox window: {error.GetType().Name}; HRESULT=0x{error.HResult:X8}");
            };
            BrowserContainer.Content = m_strawfoxView;
        }

        private void ReleaseEdgeControl()
        {
            if (Browser == null) return;
            UnsubscribeEdgePane();
            ReleaseBrowserPointer("control released");
            var browser = Browser;
            Browser = null;
            m_responseProbe = null;
            m_rendererStalled = false;
            m_initialNavigation = m_waitingForStart = m_documentReady = m_errorDocument = false;
            var startup = m_edgeStartup;
            m_edgeStartup = null;
            startup?.Cancel();
            m_initializingBrowser = false;
            m_navigatedWindow = null;
            m_navigationId = 0;
            m_browserWatchdog.Stop();
            var core = m_edgeCore;
            m_edgeCore = null;
            if (core != null)
            {
                try
                {
                    var detach = m_detachEdge;
                    m_detachEdge = null;
                    detach?.Invoke();
                }
                catch (Exception error) { LogBrowserFailure($"core detach: HRESULT=0x{error.HResult:X8}"); }
            }
            browser.RemoveHandler(UIElement.PointerPressedEvent, new PointerEventHandler(Browser_PointerPressed));
            browser.CoreWebView2Initialized -= Browser_CoreWebView2Initialized;
            browser.GotFocus -= EdgeGotFocus;
            browser.LostFocus -= EdgeLostFocus;
            // WinUI 2.8.7 does not cancel native controller creation in Close().
            // Detach now, but let the pending initialization close its own control.
            if (startup == null) CloseEdgeController(browser);
            if (ReferenceEquals(BrowserContainer.Content, browser)) BrowserContainer.Content = null;
        }

        private void CloseEdgeController(Microsoft.UI.Xaml.Controls.WebView2 browser)
        {
            try { browser.Close(); }
            catch (Exception error) { LogBrowserFailure($"control close: HRESULT=0x{error.HResult:X8}"); }
        }

        private void EdgeGotFocus(object sender, RoutedEventArgs args)
        {
            if (sender == Browser) LogBrowserFailure("input: browser gained focus");
        }

        private void EdgeLostFocus(object sender, RoutedEventArgs args)
        {
            if (sender == Browser) LogBrowserFailure("input: browser lost focus");
        }

        private bool NoControllerConnected()
        {
            try
            {
                return Gamepad.Gamepads.Count == 0 && RawGameController.RawGameControllers.Count == 0;
            }
            catch (Exception error)
            {
                LogBrowserFailure($"controller detection unavailable: HRESULT=0x{error.HResult:X8}");
                return false;
            }
        }

        private void SubscribeEdgePane()
        {
            if (m_edgePane != null || !m_isLoaded || m_webViewClosed) return;
            try
            {
                var pane = InputPane.GetForCurrentView();
                pane.Showing += EdgePane_Showing;
                m_edgePane = pane;
            }
            catch (Exception error) { LogBrowserFailure($"keyboard subscription: HRESULT=0x{error.HResult:X8}"); }
        }

        private void UnsubscribeEdgePane()
        {
            var pane = m_edgePane;
            m_edgePane = null;
            if (pane == null) return;
            try { pane.Showing -= EdgePane_Showing; }
            catch (Exception error) { LogBrowserFailure($"keyboard detach: HRESULT=0x{error.HResult:X8}"); }
        }

        private async void EdgePane_Showing(InputPane sender, InputPaneVisibilityEventArgs args)
        {
            var browser = Browser;
            if (browser == null || m_window?.IsActive != true || !NoControllerConnected()) return;
            try
            {
                // Let Xbox finish showing the pane. Recheck hot-plug and focus before hiding it.
                await Dispatcher.RunAsync(Windows.UI.Core.CoreDispatcherPriority.Normal, () =>
                {
                    if (browser != Browser || m_edgePane == null || m_webViewClosed || !m_isLoaded ||
                        m_window?.IsActive != true || m_window.Visibility != Visibility.Visible) return;
                    var element = FocusManager.GetFocusedElement() as DependencyObject;
                    while (element != null && element != browser) element = VisualTreeHelper.GetParent(element);
                    if ((element == browser || browser.FocusState != FocusState.Unfocused) && NoControllerConnected())
                        m_edgePane.TryHide();
                });
            }
            catch (Exception error) { LogBrowserFailure($"keyboard policy: HRESULT=0x{error.HResult:X8}"); }
        }

        private async void RestoreEdgeFocus()
        {
            var browser = Browser;
            if (browser == null || !m_isLoaded || m_window?.IsActive != true) return;
            try
            {
                // Wait for the activation click and the XAML visibility change to finish.
                await Dispatcher.RunAsync(Windows.UI.Core.CoreDispatcherPriority.Low, () =>
                {
                    if (browser != Browser || !m_isLoaded || m_webViewClosed || m_browserStartupFailed ||
                        m_window?.IsActive != true || m_window.Visibility != Visibility.Visible ||
                        m_edgeCore == null || !browser.IsLoaded || !browser.IsHitTestVisible ||
                        browser.FocusState != FocusState.Unfocused || BrowserError.Visibility == Visibility.Visible) return;
                    var focused = FocusManager.GetFocusedElement() as FrameworkElement;
                    if (focused != null && focused != this && focused.Name != "DesktopFocusSink" &&
                        focused != BrowserContainer) return;
                    LogBrowserFailure("restore browser focus: " + browser.Focus(FocusState.Programmatic));
                });
            }
            catch (Exception error) { LogBrowserFailure($"restore focus: HRESULT=0x{error.HResult:X8}"); }
        }
        private void Browser_CoreWebView2Initialized(Microsoft.UI.Xaml.Controls.WebView2 sender,
            Microsoft.UI.Xaml.Controls.CoreWebView2InitializedEventArgs args)
        {
            if (m_webViewClosed || !ReferenceEquals(sender, Browser)) return;
            if (args.Exception != null)
            {
                LogBrowserFailure($"core initialization failed: {args.Exception.GetType().Name}; HRESULT=0x{args.Exception.HResult:X8}");
                HandleStartupFailure(sender, args.Exception);
            }
            else
            {
                m_browserStage = "core initialized; waiting for navigation";
                LogBrowserFailure("core initialized; coreAvailable=" + (sender.CoreWebView2 != null));
            }
        }

        private async void HandleStartupFailure(Microsoft.UI.Xaml.Controls.WebView2 browser, Exception error)
        {
            // Both CoreWebView2Initialized and the awaited operation can report the same failure.
            if (m_browserStartupFailed || m_webViewClosed || browser != Browser) return;
            m_browserStartupFailed = true;
            m_browserWatchdog.Stop();
            if (browser != null && !m_activationRetried && error.HResult == unchecked((int)0x80080005))
            {
                m_activationRetried = true;
                var window = m_window;
                await Task.Delay(1500);
                if (m_webViewClosed || browser != Browser || window != m_window) return;
                if (m_isLoaded && window?.Visibility == Visibility.Visible)
                {
                    LogBrowserFailure("retrying runtime activation");
                    ReleaseEdgeControl();
                    m_browserStartupFailed = false;
                    await EnsureBrowserAsync();
                    return;
                }
            }
            ShowBrowserError(BrowserStartupErrorText(error));
        }

        private void ShowBrowserError(string message, bool allowPageInput = false)
        {
            m_browserWatchdog.Stop();
            if (Browser != null) Browser.IsHitTestVisible = allowPageInput;
            if (!allowPageInput) ReleaseBrowserPointer("browser error");
            BrowserError.VerticalAlignment = allowPageInput ? VerticalAlignment.Top : VerticalAlignment.Stretch;
            BrowserError.Margin = allowPageInput ? new Thickness(8) : new Thickness(0);
            BrowserErrorText.Text = message;
            BrowserError.Visibility = Visibility.Visible;
        }

        private static string BrowserStartupErrorText(Exception exception)
        {
            if (exception.HResult == unchecked((int)0x80080005))
                return "The WebView2 runtime could not start its browser process (0x80080005). The page has not started loading.";
            return ShellText.Format("The web app could not be started. Try again. Error: 0x{0}", exception.HResult.ToString("X8"));
        }

        private void CheckEdgeProfile()
        {
            try
            {
                var profile = m_edgeCore.Profile;
                var path = profile.ProfilePath;
                var data = Windows.Storage.ApplicationData.Current;
                const string key = "WebView2.LastProfilePath";
                var previous = data.LocalSettings.Values[key] as string;
                var state = string.IsNullOrEmpty(path) ? "unknown" : previous == null ? "first" :
                    string.Equals(previous, path, StringComparison.OrdinalIgnoreCase) ? "same" : "changed";
                bool temporary = path?.StartsWith(data.TemporaryFolder.Path + @"\", StringComparison.OrdinalIgnoreCase) == true;
                LogBrowserFailure($"profile: path={state}; private={profile.IsInPrivateModeEnabled}; temporary={temporary}");
                if (!string.IsNullOrEmpty(path) && state != "same") data.LocalSettings.Values[key] = path;
            }
            catch (Exception ex) { LogBrowserFailure($"profile unavailable: HRESULT=0x{ex.HResult:X8}"); }
        }

        private void LogBrowserPlatform()
        {
            if (m_loggedBrowserPlatform) return;
            m_loggedBrowserPlatform = true;
            try
            {
                var info = AnalyticsInfo.VersionInfo;
                string version = "unavailable";
                if (ulong.TryParse(info.DeviceFamilyVersion, out ulong packed))
                    version = $"{(packed >> 48) & 0xffff}.{(packed >> 32) & 0xffff}.{(packed >> 16) & 0xffff}.{packed & 0xffff}";
                var packageVersion = Windows.ApplicationModel.Package.Current.Id.Version;
                LogBrowserFailure($"platform: family={info.DeviceFamily}; OS={version}; " +
                    $"packageVersion={packageVersion.Major}.{packageVersion.Minor}.{packageVersion.Build}.{packageVersion.Revision}; " +
                    $"memoryLimitMB={Windows.System.MemoryManager.AppMemoryUsageLimit / (1024 * 1024)}");
            }
            catch (Exception exception)
            {
                LogBrowserFailure($"platform query failed: HRESULT=0x{exception.HResult:X8}");
            }
        }

        private bool CanWatchStartup => m_isLoaded && !m_webViewClosed && !m_browserStartupFailed &&
            m_window?.Visibility == Visibility.Visible && Browser != null;

        private void WatchStartup()
        {
            if (CanWatchStartup) m_browserWatchdog.Start();
        }

        private void ResumeEdgeStartup()
        {
            if (CanWatchStartup && (m_initializingBrowser || m_initialNavigation) &&
                BrowserError.Visibility != Visibility.Visible)
                WatchStartup();
        }

        private static async Task<bool> HasInteractivePageAsync(Edge.CoreWebView2 core)
        {
            try
            {
                // Only a boolean crosses the WebView boundary. Exclude the initial blank page.
                return await core.ExecuteScriptAsync(
                    "location.protocol.startsWith('http') && document.readyState !== 'loading'") == "true";
            }
            catch (Exception) { return false; }
        }

        private async void BrowserWatchdog_Tick(object sender, object e)
        {
            if (!CanWatchStartup) { m_browserWatchdog.Stop(); return; }
            LogBrowserFailure($"timeout: stage={m_browserStage}; initializing={m_initializingBrowser}; controlAvailable={Browser != null}");
            if (m_waitingForStart && m_edgeCore != null && m_initialNavigation)
            {
                m_browserWatchdog.Stop();
                var core = m_edgeCore;
                var probe = HasInteractivePageAsync(core);
                var finished = await Task.WhenAny(probe, Task.Delay(2000));
                if (core != m_edgeCore || !CanWatchStartup || !m_waitingForStart || !m_initialNavigation) return;
                if (finished == probe && await probe)
                {
                    LogBrowserFailure("interactive document confirmed without navigation callback");
                    MarkDocumentReady();
                    return;
                }
                if (!m_recreatedSilentCore)
                {
                    m_recreatedSilentCore = true;
                    LogBrowserFailure("no navigation event; recreating controller once");
                    ReleaseEdgeControl();
                    _ = EnsureBrowserAsync();
                    return;
                }
                m_browserStartupFailed = true;
                ShowBrowserError(ShellText.Get("The web app did not finish starting or loading. Select Try again to restart it."));
                return;
            }
            if (m_edgeCore != null && !m_browserStartupFailed)
            {
                // A slow document can still become usable. Keep its process and session alive.
                m_browserWatchdog.Stop();
                if (m_initialNavigation)
                    ShowBrowserError(ShellText.Get("The web app did not finish starting or loading. Select Try again to restart it."), allowPageInput: true);
                return;
            }
            m_browserStartupFailed = true;
            ReleaseEdgeControl();
            ShowBrowserError(ShellText.Get("The web app did not finish starting or loading. Select Try again to restart it."));
        }

        private async Task CheckRendererResponseAsync(Edge.CoreWebView2 core)
        {
            if (m_responseProbe != null || m_initialNavigation || !CanWatchStartup ||
                BrowserError.Visibility == Visibility.Visible) return;
            var probe = m_responseProbe = HasInteractivePageAsync(core);
            try
            {
                if (await Task.WhenAny(probe, Task.Delay(5000)) != probe)
                {
                    if (probe != m_responseProbe || !CanWatchStartup || BrowserError.Visibility == Visibility.Visible) return;
                    m_rendererStalled = true;
                    ShowBrowserError(ShellText.Get("WebView2 stopped. Select Try again to restart it."), allowPageInput: true);
                }
                if (await probe && probe == m_responseProbe && m_rendererStalled && !m_browserStartupFailed)
                {
                    m_rendererStalled = false;
                    BrowserError.Visibility = Visibility.Collapsed;
                    LogBrowserFailure("renderer responsive again");
                }
            }
            finally
            {
                if (probe == m_responseProbe) m_responseProbe = null;
            }
        }

        private async void Browser_ProcessFailed(Microsoft.Web.WebView2.Core.CoreWebView2 sender,
            Microsoft.Web.WebView2.Core.CoreWebView2ProcessFailedEventArgs args)
        {
            if (m_webViewClosed || !ReferenceEquals(sender, m_edgeCore)) return;
            var kind = args.ProcessFailedKind;
            try { LogBrowserFailure($"process failed: kind={kind}; reason={args.Reason}; exit={args.ExitCode}"); }
            catch (Exception) { LogBrowserFailure($"process failed: kind={kind}"); }
            switch (kind)
            {
                case Edge.CoreWebView2ProcessFailedKind.RenderProcessUnresponsive:
                    await Task.Yield();
                    if (sender == m_edgeCore) await CheckRendererResponseAsync(sender);
                    break;
                case Microsoft.Web.WebView2.Core.CoreWebView2ProcessFailedKind.BrowserProcessExited:
                case Microsoft.Web.WebView2.Core.CoreWebView2ProcessFailedKind.RenderProcessExited:
                    m_browserStartupFailed = true;
                    m_browserWatchdog.Stop();
                    // Leave the native callback before destroying its controller.
                    await Task.Yield();
                    if (m_webViewClosed || sender != m_edgeCore) return;
                    if (m_isLoaded && m_window?.Visibility == Visibility.Visible &&
                        DateTimeOffset.UtcNow - m_lastProcessRestart > TimeSpan.FromMinutes(1))
                    {
                        m_lastProcessRestart = DateTimeOffset.UtcNow;
                        LogBrowserFailure("recreating WebView2 after process exit");
                        ReleaseEdgeControl();
                        m_browserStartupFailed = false;
                        BrowserError.Visibility = Visibility.Collapsed;
                        await EnsureBrowserAsync();
                        return;
                    }
                    ShowBrowserError(ShellText.Get("WebView2 stopped. Select Try again to restart it."));
                    break;
            }
        }

        private bool TryInitializeRuntimeServices()
        {
            if (m_runtimeInitialized || Windows.ApplicationModel.DesignMode.DesignModeEnabled) return m_runtimeInitialized;
            // Do not invoke App.ServiceProvider until it has been configured: its
            // getter intentionally throws when the application is not running.
            if (!App.HasServiceProvider) return false;
            m_windowManager = App.ServiceProvider.GetRequiredService<IWindowManagerService>();
            m_webAppService = App.ServiceProvider.GetRequiredService<IWebAppService>();
            m_mouseInput = App.ServiceProvider.GetRequiredService<IMouseInputService>();
            m_windowManager.Windows.CollectionChanged += Windows_CollectionChanged;
            m_runtimeInitialized = true;
            SubscribeMouse();
            return true;
        }

        private void SubscribeMouse()
        {
            if (!m_isLoaded || m_mouseSubscribed || m_mouseInput == null || m_webViewClosed) return;
            m_mouseInput.InputChanged += MouseInput_InputChanged;
            m_mouseSubscribed = true;
        }

        private void Windows_CollectionChanged(object sender, System.Collections.Specialized.NotifyCollectionChangedEventArgs e)
        {
            if (m_window != null && !m_windowManager.Windows.Contains(m_window)) ShutdownWebView();
        }

        private void WebAppWindow_DataContextChanged(FrameworkElement sender, DataContextChangedEventArgs args)
        {
            if (m_window != null) m_window.PropertyChanged -= Window_PropertyChanged;
            if (m_window != null && !ReferenceEquals(m_window, args.NewValue))
            {
                ReleaseEdgeControl();
                m_browserStartupFailed = false;
                m_recreatedSilentCore = false;
                m_lastProcessRestart = default(DateTimeOffset);
                m_initialNavigation = false;
                BrowserError.Visibility = Visibility.Collapsed;
            }
            m_window = args.NewValue as WebAppWindowModel;
            m_activationRetried = false;
            if (m_window == null) return;
            Width = m_window.Width;
            Height = m_window.Height;
            m_window.PropertyChanged += Window_PropertyChanged;
            LogBrowserFailure("view loaded; size=" + ActualWidth + "x" + ActualHeight);
            _ = EnsureBrowserAsync();
        }

        private async Task EnsureBrowserAsync()
        {
            if (!m_isLoaded || m_webViewClosed || m_window?.App == null || m_browserStartupFailed) return;
            if (m_initializingBrowser || m_navigatedWindow == m_window || Windows.ApplicationModel.DesignMode.DesignModeEnabled) return;
            var window = m_window;
            Microsoft.UI.Xaml.Controls.WebView2 browser = null;
            try
            {
                if (window.App.UseStrawfoxWindow) { EnsureStrawfoxControl(); return; }
                if (window.Visibility != Visibility.Visible) return;
                // Attaching the control may synchronously raise Loaded.
                m_initializingBrowser = true;
                EnsureEdgeControl();
                browser = Browser;
                if (!Uri.TryCreate(window.App.StartUri, UriKind.Absolute, out Uri uri) ||
                    (uri.Scheme != Uri.UriSchemeHttp && uri.Scheme != Uri.UriSchemeHttps))
                    throw new ArgumentException("Invalid web app address.");
                LogBrowserPlatform();
                m_browserStage = "waiting for layout or core";
                ArmStartup(false);
                browser.ApplyTemplate();
                LogBrowserFailure($"initialization requested; loaded={browser.IsLoaded}; size={browser.ActualWidth:F0}x{browser.ActualHeight:F0}");
                using (var startup = new System.Threading.CancellationTokenSource())
                {
                    m_edgeStartup = startup;
                    try { await WebViewStartup.InitializeAsync(browser, startup.Token); }
                    finally
                    {
                        if (m_edgeStartup == startup) m_edgeStartup = null;
                        if (startup.IsCancellationRequested) CloseEdgeController(browser);
                    }
                }
                if (m_webViewClosed || m_browserStartupFailed || m_window != window || !ReferenceEquals(browser, Browser)) return;
                if (!m_isLoaded || window.Visibility != Visibility.Visible)
                {
                    // Loaded/Visibility will resume using this initialized control.
                    m_browserWatchdog.Stop();
                    LogBrowserFailure("navigation deferred until window is visible");
                    return;
                }
                m_edgeCore = browser.CoreWebView2;
                CheckEdgeProfile();
                AttachEdge(m_edgeCore);
                m_initialNavigation = true;
                m_retriedNavigation = false;
                m_navigatedWindow = window;
                browser.IsHitTestVisible = true;
                m_browserStage = "navigation requested";
                ArmStartup(true);
                browser.Source = uri;
                LogBrowserFailure($"source assigned; loaded={browser.IsLoaded}; size={browser.ActualWidth}x{browser.ActualHeight}");
            }
            catch (Exception exception)
            {
                if (!m_webViewClosed && m_window == window && (browser == null || ReferenceEquals(browser, Browser)))
                {
                    LogBrowserFailure($"initialization: {exception.GetType().Name}; HRESULT=0x{exception.HResult:X8}");
                    HandleStartupFailure(Browser, exception);
                }
            }
            finally
            {
                if (browser == null || ReferenceEquals(browser, Browser)) m_initializingBrowser = false;
            }
        }

        private void Browser_NavigationStarting(Microsoft.Web.WebView2.Core.CoreWebView2 sender,
            Microsoft.Web.WebView2.Core.CoreWebView2NavigationStartingEventArgs args)
        {
            if (m_webViewClosed || m_browserStartupFailed || sender != m_edgeCore) return;
            if (args.IsRedirected || args.IsUserInitiated ||
                (m_navigationId != 0 && m_navigationId != args.NavigationId))
                m_retriedNavigation = true;
            m_errorDocument = false;
            m_responseProbe = null;
            m_rendererStalled = false;
            m_documentReady = false;
            m_navigationId = args.NavigationId;
            m_browserStage = "navigation started";
            if (m_initialNavigation && m_waitingForStart) ArmStartup(false);
            LogBrowserFailure($"navigation started: id={m_navigationId}; redirect={args.IsRedirected}");
            Browser.IsHitTestVisible = true;
            BrowserError.Visibility = Visibility.Collapsed;
        }

        private bool AcceptNavigation(Edge.CoreWebView2 core, ulong id)
        {
            if (core != m_edgeCore || m_webViewClosed || m_browserStartupFailed) return false;
            // Never discard a first document just because NavigationStarting was missed.
            if (m_waitingForStart && m_initialNavigation && m_navigationId == 0)
            {
                m_navigationId = id;
                m_browserStage = "navigation observed";
                ArmStartup(false);
                LogBrowserFailure($"navigation observed without start: id={id}");
            }
            return id == m_navigationId;
        }

        private void Browser_ContentLoading(Microsoft.Web.WebView2.Core.CoreWebView2 sender,
            Microsoft.Web.WebView2.Core.CoreWebView2ContentLoadingEventArgs args)
        {
            if (!AcceptNavigation(sender, args.NavigationId)) return;
            m_errorDocument = args.IsErrorPage;
            LogBrowserFailure($"content loading: id={args.NavigationId}; errorPage={m_errorDocument}");
        }

        private void Browser_DomReady(Microsoft.Web.WebView2.Core.CoreWebView2 sender,
            Microsoft.Web.WebView2.Core.CoreWebView2DOMContentLoadedEventArgs args)
        {
            if (!AcceptNavigation(sender, args.NavigationId) || m_errorDocument) return;
            MarkDocumentReady();
            LogBrowserFailure($"DOM ready: id={args.NavigationId}");
        }

        private void MarkDocumentReady()
        {
            m_browserWatchdog.Stop();
            m_waitingForStart = false;
            m_browserStage = "DOM ready";
            m_documentReady = true;
            m_initialNavigation = false;
            Browser.IsHitTestVisible = true;
            BrowserError.Visibility = Visibility.Collapsed;
            RestoreEdgeFocus();
        }

        private async void RetryBrowser_Click(object sender, RoutedEventArgs e)
        {
            if (m_webViewClosed || (m_initializingBrowser && !m_browserStartupFailed)) return;
            LogBrowserFailure("retry requested");
            m_recreatedSilentCore = false;
            m_activationRetried = false;
            if (!m_browserStartupFailed && !m_rendererStalled && m_edgeCore != null)
            {
                try
                {
                    BrowserError.Visibility = Visibility.Collapsed;
                    m_initialNavigation = true;
                    m_documentReady = m_errorDocument = false;
                    m_retriedNavigation = false;
                    m_navigationId = 0;
                    Browser.IsHitTestVisible = true;
                    ArmStartup(true);
                    m_edgeCore.Navigate(m_window.App.StartUri);
                    return;
                }
                catch (Exception error)
                {
                    LogBrowserFailure($"navigation retry failed: HRESULT=0x{error.HResult:X8}");
                }
            }
            m_browserStartupFailed = false;
            BrowserError.Visibility = Visibility.Collapsed;
            if (m_window?.App?.UseStrawfoxWindow == true)
            {
                m_strawfoxView?.Dispose();
                m_strawfoxView = null;
                BrowserContainer.Content = null;
                await EnsureBrowserAsync();
                return;
            }
            ReleaseEdgeControl();
            await EnsureBrowserAsync();
        }

        private void LogBrowserFailure(string detail)
        {
            factoryos_10x_shell.Services.WebApps.WebAppDiagnostics.Write(m_window, "backend", detail);
        }
        private void Window_PropertyChanged(object sender, System.ComponentModel.PropertyChangedEventArgs e)
        {
            if (m_webViewClosed || m_window == null || sender != m_window) return;
            if (e.PropertyName == nameof(WebAppWindowModel.Visibility) && m_window.App?.UseStrawfoxWindow != true)
            {
                if (m_window.Visibility == Visibility.Visible)
                {
                    ResumeEdgeStartup();
                    _ = EnsureBrowserAsync();
                }
                else m_browserWatchdog.Stop();
            }
            if ((e.PropertyName == nameof(WebAppWindowModel.IsActive) && !m_window.IsActive) ||
                (e.PropertyName == nameof(WebAppWindowModel.Visibility) && m_window.Visibility != Visibility.Visible))
                ReleaseBrowserPointer("window inactive");
            if (e.PropertyName == nameof(WebAppWindowModel.IsActive) && m_window.IsActive ||
                e.PropertyName == nameof(WebAppWindowModel.Visibility) && m_window.Visibility == Visibility.Visible)
                RestoreEdgeFocus();
            if (e.PropertyName == nameof(WebAppWindowModel.Width)) Width = m_window.Width;
            if (e.PropertyName == nameof(WebAppWindowModel.Height)) Height = m_window.Height;
            m_strawfoxView?.UpdateActivation();
            FrameworkElement container = VisualTreeHelper.GetParent(this) as FrameworkElement;
            if (container == null) return;
            if (e.PropertyName == nameof(WebAppWindowModel.ZIndex)) Canvas.SetZIndex(container, m_window.ZIndex);
            if (e.PropertyName == nameof(WebAppWindowModel.Visibility)) container.Visibility = m_window.Visibility;
        }

        private void Root_PointerPressed(object sender, PointerRoutedEventArgs e)
        {
            if (m_window?.IsActive == true) return;
            TryInitializeRuntimeServices();
            m_windowManager?.Activate(m_window);
        }

        private void Browser_PointerPressed(object sender, PointerRoutedEventArgs e)
        {
            if (sender != Browser || m_webViewClosed || m_window == null) return;
            var pressedBrowser = Browser;
            if (!m_loggedFirstPress)
            {
                m_loggedFirstPress = true;
                LogBrowserFailure($"input: first press; active={m_window.IsActive}; focus={pressedBrowser.FocusState}; handled={e.Handled}");
            }
            TryInitializeRuntimeServices();
            if (!m_window.IsActive) m_windowManager?.Activate(m_window);
            if (pressedBrowser == Browser && pressedBrowser != null && pressedBrowser.IsLoaded && pressedBrowser.FocusState == FocusState.Unfocused)
            {
                try { if (!pressedBrowser.Focus(FocusState.Pointer)) LogBrowserFailure("pointer focus declined"); }
                catch (Exception error) { LogBrowserFailure($"focus: HRESULT=0x{error.HResult:X8}"); }
            }
        }

        private void ReleaseBrowserPointer(string reason)
        {
            var browser = Browser;
            if (browser == null) return;
            try
            {
                int captures = browser.PointerCaptures?.Count ?? 0;
                if (captures == 0) return;
                browser.ReleasePointerCaptures();
                LogBrowserFailure($"pointer capture released: reason={reason}; count={captures}");
            }
            catch (Exception error)
            {
                LogBrowserFailure($"pointer release failed: HRESULT=0x{error.HResult:X8}");
            }
        }

        private void TitleBar_PointerPressed(object sender, PointerRoutedEventArgs e)
        {
            if (m_window == null || m_window.IsMaximized) return;
            TryInitializeRuntimeServices();
            m_dragging = true;
            Point position = e.GetCurrentPoint(this).Position;
            // Store the starting point in desktop coordinates. PointerMoved on the
            // title bar can stop once the pointer leaves it, so movement itself is
            // updated from the CoreWindow mouse stream below.
            m_dragStart = new Point(m_window.Left + position.X, m_window.Top + position.Y);
            m_startLeft = m_window.Left;
            m_startTop = m_window.Top;
            TitleBar.CapturePointer(e.Pointer);
            m_windowManager?.Activate(m_window);
        }

        private void TitleBar_PointerMoved(object sender, PointerRoutedEventArgs e)
        {
            MoveWindow(e.GetCurrentPoint(this).Position);
        }

        private void TitleBar_PointerReleased(object sender, PointerRoutedEventArgs e)
        {
            m_dragging = false;
            TitleBar.ReleasePointerCaptures();
        }

        private void TitleBar_PointerCaptureLost(object sender, PointerRoutedEventArgs e)
        {
            m_dragging = false;
        }

        private void ResizeGrip_PointerPressed(object sender, PointerRoutedEventArgs e)
        {
            if (m_window == null || m_window.IsMaximized) return;
            if (m_resizing || !WindowResize.TryCapture(sender, e)) return;
            m_windowManager?.Activate(m_window);
            m_resizing = true;
            m_resizeCorner = WindowResize.CornerFromTag((sender as FrameworkElement)?.Tag);
            m_resizeStart = e.GetCurrentPoint(WindowResize.CoordinateSpace(this)).Position;
            m_startLeft = m_window.Left;
            m_startTop = m_window.Top;
            m_startWidth = m_window.Width;
            m_startHeight = m_window.Height;
            e.Handled = true;
        }

        private void ResizeGrip_PointerMoved(object sender, PointerRoutedEventArgs e)
        {
            if (!m_resizing) return;
            Rect bounds = WindowResize.Calculate(m_resizeCorner, m_resizeStart,
                e.GetCurrentPoint(WindowResize.CoordinateSpace(this)).Position,
                new Rect(m_startLeft, m_startTop, m_startWidth, m_startHeight), 360, 260);
            m_window.Left = bounds.X; m_window.Top = bounds.Y;
            m_window.Width = bounds.Width; m_window.Height = bounds.Height;
            UpdateCanvasPosition();
        }

        private void ResizeGrip_PointerReleased(object sender, PointerRoutedEventArgs e)
        {
            m_resizing = false;
            (sender as UIElement)?.ReleasePointerCaptures();
        }

        private void ResizeGrip_PointerCaptureLost(object sender, PointerRoutedEventArgs e)
        {
            m_resizing = false;
        }

        private void MouseInput_InputChanged(object sender, MouseInputChangedEventArgs e)
        {
            if (m_window == null || m_window.Visibility != Visibility.Visible) return;
            if (e.Kind == MouseInputChangeKind.Released)
            {
                m_dragging = false;
                m_resizing = false;
            }
            if (m_dragging)
            {
                MoveWindow(new Point(e.Snapshot.X / s_pointerScale - m_window.Left, e.Snapshot.Y / s_pointerScale - m_window.Top));
            }
        }

        private async void Browser_NavigationCompleted(Microsoft.Web.WebView2.Core.CoreWebView2 sender, Microsoft.Web.WebView2.Core.CoreWebView2NavigationCompletedEventArgs args)
        {
            if (!AcceptNavigation(sender, args.NavigationId)) return;
            int httpStatus = 0;
            try { httpStatus = args.HttpStatusCode; }
            catch (Exception ex) { LogBrowserFailure($"HTTP status unavailable: HRESULT=0x{ex.HResult:X8}"); }
            LogBrowserFailure($"navigation completed: id={args.NavigationId}; success={args.IsSuccess}; status={args.WebErrorStatus}; http={httpStatus}");
            if (!args.IsSuccess)
            {
                var status = args.WebErrorStatus;
                if (status == Microsoft.Web.WebView2.Core.CoreWebView2WebErrorStatus.OperationCanceled) return;
                if (m_initialNavigation && !m_retriedNavigation && httpStatus == 0 &&
                    (status == Microsoft.Web.WebView2.Core.CoreWebView2WebErrorStatus.ConnectionAborted ||
                     status == Microsoft.Web.WebView2.Core.CoreWebView2WebErrorStatus.Unknown))
                {
                    m_retriedNavigation = true;
                    ulong failedId = args.NavigationId;
                    await Task.Delay(1200);
                    if (sender != m_edgeCore || m_browserStartupFailed || failedId != m_navigationId || !m_initialNavigation) return;
                    try
                    {
                        LogBrowserFailure("retrying initial navigation on existing core");
                        m_browserWatchdog.Stop();
                        WatchStartup();
                        sender.Navigate(m_window.App.StartUri);
                        return;
                    }
                    catch (Exception error) { LogBrowserFailure($"retry: HRESULT=0x{error.HResult:X8}"); }
                }
                // NavigationCompleted can report a late failure after the document became interactive.
                if (m_documentReady && !m_errorDocument)
                {
                    LogBrowserFailure("keeping interactive document after late navigation failure");
                    return;
                }
                ShowBrowserError(ShellText.Format("Could not load this page ({0}). Check your connection and try again.", status));
                return;
            }
            m_browserWatchdog.Stop();
            m_browserStage = "navigation completed";
            m_initialNavigation = false;
            Browser.IsHitTestVisible = true;
            BrowserError.Visibility = Visibility.Collapsed;
            if (!m_documentReady) RestoreEdgeFocus();
            await CaptureFaviconAsync();
        }

        private async System.Threading.Tasks.Task CaptureFaviconAsync()
        {
            var browser = Browser;
            var window = m_window;
            var core = m_edgeCore;
            if (m_webViewClosed || window?.App == null || core == null || !string.IsNullOrEmpty(window.App.IconUri)) return;
            try
            {
                const string script = "(() => { const link = [...document.querySelectorAll('link[rel~=icon]')].find(x => x.href); return link ? new URL(link.href, location.href).href : new URL('/favicon.ico', location.origin).href; })()";
                string jsonResult = await core.ExecuteScriptAsync(script);
                if (m_webViewClosed || core != m_edgeCore || !ReferenceEquals(browser, Browser) || m_window != window) return;
                string faviconUri = JsonConvert.DeserializeObject<string>(jsonResult);
                if (m_webAppService != null)
                    await m_webAppService.SaveFaviconAsync(window.App, faviconUri);
            }
            catch
            {
                // Some pages prevent script execution; their default globe remains.
            }
        }

        private void Minimize_Click(object sender, RoutedEventArgs e)
        {
            TryInitializeRuntimeServices();
            if (m_window?.IsActive == true && Browser != null && NoControllerConnected()) HideOnScreenKeyboard();
            m_windowManager?.Minimize(m_window);
        }

        private static void HideOnScreenKeyboard()
        {
            try
            {
                InputPane.GetForCurrentView().TryHide();
            }
            catch
            {
                // InputPane is unavailable in the XAML designer.
            }
        }
        private void Maximize_Click(object sender, RoutedEventArgs e)
        {
            TryInitializeRuntimeServices();
            m_windowManager?.ToggleMaximize(m_window);
            UpdateCanvasPosition();
        }
        private void Close_Click(object sender, RoutedEventArgs e)
        {
            TryInitializeRuntimeServices();
            if (m_strawfoxView != null) { m_windowManager?.Close(m_window); return; }
            ShutdownWebView();
            m_windowManager?.Close(m_window);
        }

        public void ShutdownWebView()
        {
            if (m_webViewClosed) return;
            LogBrowserFailure("backend shutdown");
            m_webViewClosed = true;
            UnsubscribeEdgePane();
            m_browserWatchdog.Stop();
            if (m_mouseInput != null)
                m_mouseInput.InputChanged -= MouseInput_InputChanged;
            m_mouseSubscribed = false;
            if (m_windowManager != null) m_windowManager.Windows.CollectionChanged -= Windows_CollectionChanged;
            if (m_window != null) m_window.PropertyChanged -= Window_PropertyChanged;
            m_strawfoxView?.Dispose();
            m_strawfoxView = null;
            ReleaseEdgeControl();
            BrowserContainer.Content = null;
        }

        private void WebAppWindow_Unloaded(object sender, RoutedEventArgs e)
        {
            // A late Unloaded from the previous tree must not disable the live view.
            if (IsLoaded || m_webViewClosed) return;
            m_isLoaded = false;
            UnsubscribeEdgePane();
            m_browserWatchdog.Stop();
            ReleaseBrowserPointer("view unloaded");
            m_dragging = m_resizing = false;
            if (m_mouseSubscribed)
            {
                m_mouseInput.InputChanged -= MouseInput_InputChanged;
                m_mouseSubscribed = false;
            }
            // Unloaded also occurs during visual-tree changes. Close() is final;
            // only call it after the actual window model has been removed.
            if (m_window == null || m_windowManager?.Windows.Contains(m_window) != true)
                ShutdownWebView();
        }

        private void UpdateCanvasPosition()
        {
            var container = VisualTreeHelper.GetParent(this) as UIElement;
            if (container == null || m_window == null) return;
            Canvas.SetLeft(container, m_window.Left);
            Canvas.SetTop(container, m_window.Top);
        }

        private void MoveWindow(Point localPointerPosition)
        {
            if (!m_dragging || m_window == null) return;
            double pointerX = m_window.Left + localPointerPosition.X;
            double pointerY = m_window.Top + localPointerPosition.Y;
            m_window.Left = Math.Max(0, m_startLeft + pointerX - m_dragStart.X);
            m_window.Top = Math.Max(0, m_startTop + pointerY - m_dragStart.Y);
            UpdateCanvasPosition();
        }
    }
}
