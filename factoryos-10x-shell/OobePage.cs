using System;
using System.Threading.Tasks;
using factoryos_10x_shell.Services.Helpers;
using Windows.Storage;
using Windows.Networking.Connectivity;
using Windows.UI;
using Windows.UI.Xaml;
using Windows.UI.Xaml.Controls;
using Windows.UI.Xaml.Media;
using Windows.UI.Xaml.Navigation;

namespace factoryos_10x_shell
{
    public sealed partial class OobePage : Page
    {
        private const string Key = "DesktopMode.OobeCompleted";
        internal static bool Completed => ApplicationData.Current.LocalSettings.Values[Key] as bool? == true;
        private readonly DispatcherTimer timeout = new DispatcherTimer();
        private MediaElement intro;
        private WebView browser;
        private object arguments;
        private bool setup, finished;

        public OobePage()
        {
            InitializeComponent();
            skip.Content = ShellText.Get("Skip intro");
            skip.Click += (s, e) => Advance();
            timeout.Tick += (s, e) => { timeout.Stop(); if (setup) ShowFallback(); else Advance(); };
        }

        protected override void OnNavigatedTo(NavigationEventArgs e)
        {
            arguments = e.Parameter;
            skip.Visibility = arguments is Action ? Visibility.Visible : Visibility.Collapsed;
            bool xbox = Windows.System.Profile.AnalyticsInfo.VersionInfo.DeviceFamily == "Windows.Xbox";
            // Debug replay is already hosted under MainPage's scaled ContentRoot.
            if (xbox && !(arguments is Action))
            {
                const double scale = MainPage.XboxDesktopScale;
                root.HorizontalAlignment = HorizontalAlignment.Left;
                root.VerticalAlignment = VerticalAlignment.Top;
                root.RenderTransform = new ScaleTransform { ScaleX = scale, ScaleY = scale };
                SizeChanged += ResizeXboxSetup;
                ResizeXboxSetup(this, null);
            }
            ShellDiagnostics.RecordCheckpoint(arguments is Action ? "OOBE replay: intro" : "OOBE initial: intro");
            try
            {
                intro = new MediaElement { AutoPlay = true, Stretch = Stretch.Uniform };
                intro.MediaEnded += (s, a) => { if (!setup) Advance(); };
                intro.MediaFailed += (s, a) =>
                {
                    if (setup || s != intro) return;
                    ShellDiagnostics.RecordCheckpoint("OOBE intro failed: " + a.ErrorMessage);
                    Advance();
                };
                intro.Loaded += (s, a) =>
                {
                    if (setup || s != intro || intro.Source != null) return;
                    try
                    {
                        intro.Source = new Uri(xbox ? "ms-appx:///Assets/OobeIntroXbox.mp4"
                                                   : "ms-appx:///Oobe/media/oobe-intro.mp4");
                    }
                    catch (Exception ex)
                    {
                        ShellDiagnostics.RecordException("OOBE intro", ex);
                        Advance();
                    }
                };
                root.Children.Insert(0, intro);
                timeout.Interval = TimeSpan.FromSeconds(45);
                timeout.Start();
            }
            catch { Advance(); }
        }

        private void ResizeXboxSetup(object sender, SizeChangedEventArgs e)
        {
            if (ActualWidth <= 0 || ActualHeight <= 0) return;
            root.Width = Math.Ceiling(ActualWidth / MainPage.XboxDesktopScale);
            root.Height = Math.Ceiling(ActualHeight / MainPage.XboxDesktopScale);
        }

        private void Advance()
        {
            if (finished) return;
            if (setup) { Finish(); return; }
            setup = true;
            ShellDiagnostics.RecordCheckpoint("OOBE: setup");
            timeout.Stop();
            if (intro != null)
            {
                root.Children.Remove(intro);
                intro.Source = null;
                intro = null;
            }
            skip.Content = ShellText.Get("Skip setup");
            try
            {
                var state = AppState.Instance;
                var start = new Uri("ms-appx-web:///Oobe/index.html?initial=" +
                    (state.UseWindows11Skin ? "0" : "1") +
                    (state.ShellColorMode == ElementTheme.Dark ? "2" :
                     state.ShellColorMode == ElementTheme.Light ? "1" : "0") +
                    (state.TaskbarAlignLeft ? "1" : "0") +
                    (arguments is Action ? "&preview=1" : ""));
                browser = new WebView();
                browser.ScriptNotify += OnNotify;
                browser.NavigationStarting += (s, e) =>
                {
                    if (!string.Equals(e.Uri?.AbsoluteUri, start.AbsoluteUri, StringComparison.OrdinalIgnoreCase)) e.Cancel = true;
                };
                browser.NavigationCompleted += (s, e) => { if (!e.IsSuccess) ShowFallback(); };
                root.Children.Insert(0, browser);
                timeout.Interval = TimeSpan.FromSeconds(15);
                timeout.Start();
                browser.Navigate(start);
            }
            catch { ShowFallback(); }
        }

        private void ShowFallback()
        {
            if (finished) return;
            timeout.Stop();
            if (browser != null) browser.Visibility = Visibility.Collapsed;
            root.Children.Insert(0, new TextBlock { Text = ShellText.Get("Setup could not load. You can personalize Desktop Mode in Settings."),
                TextWrapping = TextWrapping.Wrap, HorizontalAlignment = HorizontalAlignment.Center,
                VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(32) });
            skip.Content = ShellText.Get("Continue to desktop");
            skip.Visibility = Visibility.Visible;
            skip.Focus(FocusState.Programmatic);
        }

        private async void NetworkChanged(object sender)
        {
            try
            {
                await Dispatcher.RunAsync(Windows.UI.Core.CoreDispatcherPriority.Normal, RefreshNetwork);
            }
            catch (Exception ex) { ShellDiagnostics.WriteDebug("OOBE network dispatch " + ex.HResult); }
        }

        private async void RefreshNetwork()
        {
            if (finished || browser == null) return;
            string type = "", name = "";
            try
            {
                var profile = NetworkInformation.GetInternetConnectionProfile();
                if (profile != null && profile.GetNetworkConnectivityLevel() == NetworkConnectivityLevel.InternetAccess)
                {
                    type = profile.IsWlanConnectionProfile || profile.GetSignalBars() > 0 ? "Wi-Fi" : "Ethernet";
                    var names = profile.GetNetworkNames();
                    name = names.Count > 0 ? names[0] : profile.ProfileName;
                }
            }
            catch (Exception ex) { ShellDiagnostics.WriteDebug("OOBE network profile " + ex.HResult); }
            try
            {
                await browser.InvokeScriptAsync("showNetwork", new[] { type, name ?? "" });
            }
            catch (Exception ex) { ShellDiagnostics.WriteDebug("OOBE network display " + ex.HResult); }
        }

        private string pendingLanguage;
        private bool savingProfile;
        private ApplicationDataCompositeValue pendingProfile;

        private async void OnNotify(object sender, NotifyEventArgs e)
        {
            if (finished || savingProfile || sender != browser) return;
            if (e.Value == "localize")
            {
                try
                {
                    await browser.InvokeScriptAsync("startSetup", new[] {
                        ShellText.LanguageTag, ShellText.RightToLeft ? "rtl" : "ltr", ShellText.SetupJson(), ShellText.Languages().Stringify(), ShellText.Language
                    });
                }
                catch (Exception ex) { ShellDiagnostics.WriteDebug("OOBE language " + ex.HResult); }
                return;
            }
            if (e.Value.StartsWith("language|", StringComparison.Ordinal))
            {
                var code = e.Value.Substring(9);
                try
                {
                    if (!ShellText.Languages().ContainsKey(code)) return;
                    pendingLanguage = code;
                    await browser.InvokeScriptAsync("languageApplied", new[] {
                        ShellText.TagFor(code), code == "ar" || code == "fa" || code == "he" ? "rtl" : "ltr",
                        ShellText.SetupJson(code)
                    });
                }
                catch (Exception ex) { ShellDiagnostics.WriteDebug("OOBE language change " + ex.HResult); }
                return;
            }
            if (e.Value.StartsWith("account|", StringComparison.Ordinal))
            {
                savingProfile = true;
                skip.IsEnabled = false;
                string result = "error";
                try
                {
                    var fields = Windows.Data.Json.JsonObject.Parse(e.Value.Substring(8));
                    string name = fields.GetNamedString("name").Trim();
                    string password = fields.GetNamedString("password");
                    if (name.Length > 0 && name.Length <= 64 && password.Length <= 128)
                    {
                        var profile = password.Length == 0
                            ? new ApplicationDataCompositeValue { ["Name"] = name, ["PasswordDisabled"] = true }
                            : await System.Threading.Tasks.Task.Run(() => LocalProfile.Create(name, password));
                        if (finished || sender != browser) return;
                        pendingProfile = profile;
                        result = "ok";
                    }
                }
                catch (Exception ex) { ShellDiagnostics.WriteDebug("OOBE local profile " + ex.HResult); }
                finally
                {
                    savingProfile = false;
                    skip.IsEnabled = true;
                }
                try { await browser.InvokeScriptAsync("accountResult", new[] { result }); }
                catch (Exception ex) { ShellDiagnostics.WriteDebug("OOBE profile response " + ex.HResult); }
                return;
            }
            if (e.Value == "ready")
            {
                timeout.Stop();
                browser.Focus(FocusState.Programmatic);
                NetworkInformation.NetworkStatusChanged -= NetworkChanged;
                NetworkInformation.NetworkStatusChanged += NetworkChanged;
                RefreshNetwork();
                return;
            }
            if (e.Value == "networkStatus")
            {
                RefreshNetwork();
                return;
            }
            if (e.Value == "network")
            {
                try
                {
                    if (!await Windows.System.Launcher.LaunchUriAsync(new Uri("ms-settings:network")))
                        ShellDiagnostics.WriteDebug("OOBE network settings unavailable");
                }
                catch (Exception ex) { ShellDiagnostics.RecordException("OOBE network settings", ex); }
                return;
            }
            if (e.Value == "loopback")
            {
                string bits = "";
                try { bits = Controls.QrCodeImage.GetModules(Controls.LoopbackHelp.Guide); }
                catch (Exception ex) { ShellDiagnostics.WriteDebug("OOBE QR failed " + ex.HResult); }
                try
                {
                    await browser.InvokeScriptAsync("showLoopback", new[] { bits, Controls.LoopbackHelp.Guide });
                }
                catch (Exception ex) { ShellDiagnostics.WriteDebug("OOBE guide failed " + ex.HResult); }
                return;
            }
            var parts = e.Value.Split('|');
            if (parts.Length != 4 || parts[0] != "done" ||
                (parts[1] != "11" && parts[1] != "10X") ||
                (parts[2] != "System" && parts[2] != "Light" && parts[2] != "Dark") ||
                (parts[3] != "Center" && parts[3] != "Left")) return;
            var state = AppState.Instance;
            state.UseWindows11Skin = parts[1] == "11";
            state.ShellColorMode = parts[2] == "System" ? ElementTheme.Default :
                parts[2] == "Dark" ? ElementTheme.Dark : ElementTheme.Light;
            state.TaskbarAlignLeft = parts[3] == "Left";
            Finish();
        }

        private async void Finish()
        {
            if (finished || Frame == null) return;
            var frame = Frame;
            finished = true;
            var closeReplay = arguments as Action;
            if (closeReplay == null && pendingProfile != null)
            {
                try
                {
                    var settings = ApplicationData.Current.LocalSettings.Values;
                    if (pendingLanguage != null) ShellText.SaveLanguage(pendingLanguage);
                    if (!settings.ContainsKey(LocalProfile.Key)) settings[LocalProfile.Key] = pendingProfile;
                }
                catch (Exception ex)
                {
                    finished = false;
                    ShellDiagnostics.WriteDebug("OOBE profile storage " + ex.HResult);
                    skip.Content = ShellText.Get("Retry saving profile");
                    skip.Visibility = Visibility.Visible;
                    return;
                }
            }
            Cleanup();
            browser = null;
            ShellDiagnostics.RecordCheckpoint("OOBE: first logon");
            root.Background = new SolidColorBrush(Colors.Black);
            var message = new TextBlock
            {
                FontFamily = new FontFamily("Segoe UI Variable, Segoe UI"),
                FontSize = 28 * 96.0 / 72,
                Foreground = new SolidColorBrush(Colors.White),
                HorizontalAlignment = HorizontalAlignment.Center,
                VerticalAlignment = VerticalAlignment.Center,
                TextAlignment = TextAlignment.Center,
                TextWrapping = TextWrapping.Wrap,
                Margin = new Thickness(24)
            };
            root.Children.Add(message);
            await Task.Delay(1000);
            if (frame.Content != this) return;
            message.Text = ShellText.Get("Hi.");
            await Task.Delay(2000);
            if (frame.Content != this) return;
            message.Text = ShellText.Get("Getting things ready for you.");
            try
            {
                var background = new WebView { DefaultBackgroundColor = Colors.Black, IsHitTestVisible = false };
                root.Children.Insert(0, background);
                background.Navigate(new Uri("ms-appx-web:///Assets/FirstLogonAnim.html"));
            }
            catch (Exception ex)
            {
                ShellDiagnostics.WriteDebug("First logon background " + ex.HResult);
            }
            await Task.Delay(3500);
            if (frame.Content != this) return;
            message.Text = ShellText.Get("Thanks for using Desktop Mode.");
            await Task.Delay(3000);
            if (frame.Content != this) return;
            root.Children.Clear();
            ShellDiagnostics.RecordCheckpoint("OOBE: leaving");
            if (closeReplay != null)
            {
                arguments = null;
                closeReplay();
                return;
            }
            if (!frame.Navigate(typeof(MainPage), arguments))
            {
                finished = false;
                root.Children.Add(skip);
                skip.Content = ShellText.Get("Retry");
                skip.Visibility = Visibility.Visible;
                return;
            }
            frame.BackStack.Clear();
            ApplicationData.Current.LocalSettings.Values[Key] = true;
        }

        private void Cleanup()
        {
            NetworkInformation.NetworkStatusChanged -= NetworkChanged;
            timeout.Stop();
            if (browser != null) browser.ScriptNotify -= OnNotify;
            root.Children.Clear();
        }

        protected override void OnNavigatedFrom(NavigationEventArgs e)
        {
            Cleanup();
            SizeChanged -= ResizeXboxSetup;
            base.OnNavigatedFrom(e);
        }
    }
}
