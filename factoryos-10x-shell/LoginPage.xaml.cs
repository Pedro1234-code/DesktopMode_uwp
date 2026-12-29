using System;
using System.Threading.Tasks;
using factoryos_10x_shell.Services.Helpers;
using Windows.Storage;
using Windows.Networking.Connectivity;
using Windows.System;
using Windows.UI.Core;
using Windows.UI.Xaml;
using Windows.UI.Xaml.Controls;
using Windows.UI.Xaml.Input;
using Windows.UI.Xaml.Navigation;
using Windows.UI.Xaml.Media;

namespace factoryos_10x_shell
{
    public sealed partial class LoginPage : Page
    {
        private readonly DispatcherTimer clock = new DispatcherTimer();
        private object arguments;
        private bool verifying;
        private bool active;

        public LoginPage()
        {
            InitializeComponent();
            Language = ShellText.LanguageTag;
            AccountTypeLabel.Text = "Desktop Mode \u00b7 " + ShellText.Get("Local account");
            if (ShellText.RightToLeft)
                FlowDirection = Windows.UI.Xaml.FlowDirection.RightToLeft;
            clock.Tick += (sender, args) => UpdateClock();
        }

        protected override void OnNavigatedTo(NavigationEventArgs e)
        {
            arguments = e.Parameter;
            // Start opens an overlay inside the already scaled desktop. Startup uses the root frame.
            bool scaleHere = !(arguments is Action) && string.Equals(
                Windows.System.Profile.AnalyticsInfo.VersionInfo.DeviceFamily,
                "Windows.Xbox", StringComparison.OrdinalIgnoreCase);
            SizeChanged -= ResizeLoginSurface;
            if (scaleHere)
            {
                const double scale = MainPage.XboxDesktopScale;
                LoginSurface.HorizontalAlignment = HorizontalAlignment.Left;
                LoginSurface.VerticalAlignment = VerticalAlignment.Top;
                LoginSurface.RenderTransform = new ScaleTransform { ScaleX = scale, ScaleY = scale };
                SizeChanged += ResizeLoginSurface;
                ResizeLoginSurface(this, null);
            }
            else
            {
                LoginSurface.ClearValue(RenderTransformProperty);
                LoginSurface.Width = LoginSurface.Height = double.NaN;
                LoginSurface.HorizontalAlignment = HorizontalAlignment.Stretch;
                LoginSurface.VerticalAlignment = VerticalAlignment.Stretch;
            }
            DisplayName.Text = LocalProfile.Current?["Name"] as string ?? "Desktop Mode";
            Avatar.Fill = LocalProfile.Photo();
            AvatarGlyph.Visibility = Avatar.Fill == null ? Visibility.Visible : Visibility.Collapsed;
        }

        private void ResizeLoginSurface(object sender, SizeChangedEventArgs e)
        {
            if (ActualWidth <= 0 || ActualHeight <= 0) return;
            LoginSurface.Width = Math.Ceiling(ActualWidth / MainPage.XboxDesktopScale);
            LoginSurface.Height = Math.Ceiling(ActualHeight / MainPage.XboxDesktopScale);
        }

        private void PageLoaded(object sender, RoutedEventArgs e)
        {
            active = true;
            Window.Current.CoreWindow.KeyDown += WindowKeyDown;
            UpdateClock();
            ClockFadeStoryboard.Begin();
        }

        private void PageUnloaded(object sender, RoutedEventArgs e)
        {
            active = false;
            clock.Stop();
            Window.Current.CoreWindow.KeyDown -= WindowKeyDown;
            Secret.Password = "";
        }

        private static readonly Windows.Globalization.DateTimeFormatting.DateTimeFormatter LockDateFormatter =
            new Windows.Globalization.DateTimeFormatting.DateTimeFormatter(
                "dayofweek.full month.full day", new[] { ShellText.LanguageTag });

        private void UpdateClock()
        {
            var now = DateTime.Now;
            Time.Text = now.ToString("t", ShellText.FormattingCulture);
            Date.Text = LockDateFormatter.Format(now);
            clock.Stop();
            clock.Interval = TimeSpan.FromSeconds(60 - now.Second);
            clock.Start();
        }

        private void WindowKeyDown(CoreWindow sender, KeyEventArgs e)
        {
            if (e.KeyStatus.WasKeyDown || verifying) return;
            if (SignIn.Visibility == Visibility.Collapsed)
            {
                if (e.VirtualKey >= VirtualKey.GamepadA && e.VirtualKey <= VirtualKey.GamepadRightThumbstickLeft &&
                    e.VirtualKey != VirtualKey.GamepadA) return;
                e.Handled = true;
                ShowLogin();
            }
            else if (e.VirtualKey == VirtualKey.Escape || e.VirtualKey == VirtualKey.GamepadB)
            {
                e.Handled = true;
                SlideshowToLogon.Stop();
                ClockOffset.Y = 0;
                SignIn.Visibility = Visibility.Collapsed;
                SignInOptions.Visibility = Visibility.Collapsed;
                LockRootGrid.Visibility = Visibility.Visible;
                Secret.Password = "";
                Status.Text = "";
                UpdateClock();
                ClockFadeStoryboard.Begin();
            }
        }

        private void Reveal(object sender, TappedRoutedEventArgs e) => ShowLogin();

        private void DragClock(object sender, ManipulationDeltaRoutedEventArgs e)
        {
            if (SignIn.Visibility == Visibility.Visible) return;
            ClockReturn.Stop();
            ClockOffset.Y = Math.Min(0, e.Cumulative.Translation.Y);
        }

        private void Swipe(object sender, ManipulationCompletedRoutedEventArgs e)
        {
            if (SignIn.Visibility == Visibility.Visible) return;
            if (e.Cumulative.Translation.Y < -40) ShowLogin();
            else if (ClockOffset.Y < 0) ClockReturn.Begin();
        }

        private void SignIn_SizeChanged(object sender, SizeChangedEventArgs e)
        {
            // Keep the name near the screen midpoint regardless of error text or expanded options.
            double height = e.NewSize.Height;
            double scale = Math.Max(0.85, Math.Min(1, height / 982));
            LoginContent.Width = Math.Min(440 * scale, Math.Max(0, e.NewSize.Width - 24));
            double top = Math.Max(12, height / 2 - 228 * scale);
            LoginContent.Margin = new Thickness(0, top, 0, 12);
        }

        private void ShowLogin()
        {
            if (SignIn.Visibility == Visibility.Visible) return;
            clock.Stop();
            double start = ClockOffset.Y;
            ClockReturn.Stop();
            ClockOffset.Y = 0;
            var bottom = ClockPanel.TransformToVisual(LockRootGrid)
                .TransformPoint(new Windows.Foundation.Point(0, ClockPanel.ActualHeight));
            SlideshowToLogon.Stop();
            ClockExit.From = start;
            ClockExit.To = Math.Min(start, -bottom.Y);
            LoginScroll.ChangeView(null, 0, null, true);
            if (LocalProfile.PasswordDisabled(LocalProfile.Current))
                SignInAsync();
            UpdateNetwork();
            SignIn.Visibility = Visibility.Visible;
            SlideshowToLogon.Begin();
        }

        private void UpdateNetwork()
        {
            NetworkIcon.Glyph = "\uE774";
            string status = "Offline";
            try
            {
                var connection = NetworkInformation.GetInternetConnectionProfile();
                if (connection != null)
                {
                    bool wireless = connection.IsWlanConnectionProfile || connection.GetSignalBars() > 0;
                    NetworkIcon.Glyph = wireless ? "\uE701" : "\uE839";
                    status = connection.GetNetworkConnectivityLevel() == NetworkConnectivityLevel.InternetAccess
                        ? (wireless ? "Wi-Fi connected" : "Ethernet connected") : "No internet access";
                }
            }
            catch (Exception ex) { ShellDiagnostics.WriteDebug("Login network " + ex.HResult); }
            if (NetworkStatus != null) NetworkStatus.Text = ShellText.Get(status);
        }

        private void NetworkOpening(object sender, object e) => UpdateNetwork();

        private void PasswordOption_Click(object sender, RoutedEventArgs e)
        {
            SignInOptions.Visibility = Visibility.Collapsed;
            Secret.Focus(FocusState.Programmatic);
        }

        private void Options_Click(object sender, RoutedEventArgs e)
        {
            SignInOptions.Visibility = SignInOptions.Visibility == Visibility.Visible
                ? Visibility.Collapsed : Visibility.Visible;
        }

        private void Contrast_Click(object sender, RoutedEventArgs e)
        {
            ContrastLayer.Visibility = ((ToggleMenuFlyoutItem)sender).IsChecked ? Visibility.Visible : Visibility.Collapsed;
        }

        private async void Power_Click(object sender, RoutedEventArgs e)
        {
            try
            {
                if (await Launcher.LaunchUriAsync(new Uri("powerdialogcomponent:"))) return;
            }
            catch (Exception ex) { ShellDiagnostics.WriteDebug("Login power " + ex.HResult); }
            Status.Text = ShellText.Get("Power options are unavailable.");
        }

        private void RevealComplete(object sender, object e)
        {
            if (SignIn.Visibility != Visibility.Visible || verifying) return;
            LockRootGrid.Visibility = Visibility.Collapsed;
            Secret.Focus(FocusState.Programmatic);
        }

        private void PasswordKeyDown(object sender, KeyRoutedEventArgs e)
        {
            if (e.Key != VirtualKey.Enter) return;
            e.Handled = true;
            SignInAsync();
        }

        private void PasswordChanged(object sender, RoutedEventArgs e)
        {
            if (Submit != null)
                Submit.Visibility = Secret.Password.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
        }

        private void SubmitClick(object sender, RoutedEventArgs e) => SignInAsync();

        private async void SignInAsync()
        {
            if (verifying || !active) return;
            var profile = LocalProfile.Current;
            bool passwordDisabled = LocalProfile.PasswordDisabled(profile);
            string password = Secret.Password;
            if (!passwordDisabled && password.Length == 0)
            {
                Status.Text = ShellText.Get("Enter your password.");
                Secret.Focus(FocusState.Programmatic);
                return;
            }
            verifying = true;
            Options.Visibility = SignInOptions.Visibility = Visibility.Collapsed;
            Secret.Password = "";
            Credentials.Visibility = Visibility.Collapsed;
            Progress.Visibility = Visibility.Visible;
            Progress.IsActive = true;
            Status.Text = ShellText.Get("Signing in…");
            try
            {
                bool valid = passwordDisabled || await Task.Run(() => LocalProfile.Verify(profile, password));
                if (!active) return;
                if (valid)
                {
                    Status.Text = ShellText.Get("Welcome");
                    await Task.Delay(300);
                    if (!active) return;
                    if (arguments is Action unlock)
                    {
                        unlock();
                        return;
                    }
                    var frame = Frame;
                    if (frame.Navigate(typeof(MainPage), arguments))
                    {
                        frame.BackStack.Clear();
                        return;
                    }
                    Status.Text = ShellText.Get("Could not open Desktop Mode.");
                }
                else
                {
                    Status.Text = ShellText.Get("Incorrect password. Try again.");
                    await Task.Delay(1000);
                }
            }
            catch (Exception ex)
            {
                ShellDiagnostics.WriteDebug("Local sign-in " + ex.HResult);
                Status.Text = ShellText.Get("Could not sign in to Desktop Mode.");
            }
            finally
            {
                verifying = false;
                Progress.IsActive = false;
                Progress.Visibility = Visibility.Collapsed;
                Credentials.Visibility = Visibility.Visible;
                Options.Visibility = Visibility.Visible;
                if (active && Frame?.Content == this) Secret.Focus(FocusState.Programmatic);
            }
        }
    }
}
