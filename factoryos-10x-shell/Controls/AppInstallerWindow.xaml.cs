using System;
using System.Collections.Generic;
using System.Linq;
using factoryos_10x_shell.Services.Files;
using factoryos_10x_shell.Services.Helpers;
using Microsoft.Extensions.DependencyInjection;
using Windows.Foundation;
using Windows.Storage;
using Windows.Storage.Pickers;
using Windows.Storage.Streams;
using Windows.UI.Xaml;
using Windows.UI.Xaml.Controls;
using Windows.UI.Xaml.Input;
using Windows.UI.Xaml.Media;
using Windows.UI.Xaml.Media.Imaging;

namespace factoryos_10x_shell.Controls
{
    public sealed partial class AppInstallerWindow : UserControl
    {
        internal static event Action<StorageFile> OpenRequested;
        internal static void RequestOpen(StorageFile file) => OpenRequested?.Invoke(file);
        internal event Action Changed, ActivationRequested, CloseRequested;
        internal string PackageTitle { get; private set; } = ShellText.Get("App Installer");
        private readonly StorageFile m_package;
        private IReadOnlyList<StorageFile> m_dependencies = new List<StorageFile>();
        private bool m_running, m_ready, m_closed, m_installed, m_dragging;
        private Point m_start;
        private double m_left, m_top;
        private AppPackagePreview m_preview;
        private bool m_maximized;
        private Rect m_restoreBounds;
        internal bool OpensPackage(StorageFile file) => m_package?.IsEqual(file) == true;
        internal void ActivateFromTaskbar() => ActivationRequested?.Invoke();

        public AppInstallerWindow()
        {
            InitializeComponent();
            RepackAndSign.Checked += RepackOptionChanged;
            RepackAndSign.Unchecked += RepackOptionChanged;
        }

        private bool HasUpdate(bool repacked) => m_preview != null &&
            Version.TryParse(m_preview.OriginalVersion, out var version) &&
            RepackedAppRegistry.InstalledVersion(m_preview.OriginalIdentityName, repacked) is Version installed &&
            version > installed;

        private void RepackOptionChanged(object sender, RoutedEventArgs e)
        {
            if (!m_ready || m_running || m_installed) return;
            bool update = HasUpdate(RepackAndSign.IsChecked == true);
            InstallButton.Content = ShellText.Get(update ? "Update" : "Install");
            Heading.Text = update ? ShellText.Format("Update {0}", PackageTitle) : ShellText.Format("Install {0}", PackageTitle);
        }
        internal AppInstallerWindow(StorageFile package) : this()
        {
            m_package = package;
            Loaded += LoadPackage;
        }

        private async void LoadPackage(object sender, RoutedEventArgs e)
        {
            Loaded -= LoadPackage;
            try
            {
                var preview = await AppPackageService.ReadAsync(m_package);
                try { await RepackedAppRegistry.InitializeAsync(); }
                catch (Exception error)
                {
                    ShellDiagnostics.RecordException("Reading repacked app versions", error);
                    Status.Text = ShellText.Get("Could not read the repacked app history.");
                }
                if (m_closed) return;
                m_preview = preview;
                PackageTitle = preview.Name;
                Heading.Text = ShellText.Format("Install {0}", preview.Name);
                if (!HasUpdate(repacked: false) && HasUpdate(repacked: true)) RepackAndSign.IsChecked = true;
                Publisher.Text = ShellText.Format("Publisher: {0}", preview.Publisher);
                VersionText.Text = ShellText.Format("Version: {0}", preview.Version);
                Description.Text = preview.Description;
                Description.Visibility = string.IsNullOrWhiteSpace(preview.Description) ? Visibility.Collapsed : Visibility.Visible;
                SourceText.Text = ShellText.Format("Source: {0}", m_package.Name);
                Capabilities.Text = string.IsNullOrEmpty(preview.Capabilities) ? ShellText.Get("None declared") :
                    string.Join("\n", preview.Capabilities.Split('\n').Select(name => "• " + CapabilityLabel(name)));
                LaunchWhenReady.IsEnabled = !string.IsNullOrEmpty(preview.ApplicationId);
                LaunchWhenReady.IsChecked = LaunchWhenReady.IsEnabled;
                ResourceNotice.Visibility = preview.HasLocalizedResources ? Visibility.Visible : Visibility.Collapsed;
                if (preview.Logo != null)
                {
                    try
                    {
                        using (var stream = new InMemoryRandomAccessStream())
                        {
                            using (var writer = new DataWriter(stream.GetOutputStreamAt(0))) { writer.WriteBytes(preview.Logo); await writer.StoreAsync(); }
                            stream.Seek(0);
                            var bitmap = new BitmapImage { DecodePixelWidth = 144 };
                            await bitmap.SetSourceAsync(stream);
                            PackageLogo.Source = bitmap;
                            LogoFallback.Visibility = Visibility.Collapsed;
                        }
                    }
                    catch { Status.Text = ShellText.Get("The package logo could not be displayed."); }
                }
                m_ready = true;
                InstallButton.IsEnabled = true;
                RepackOptionChanged(this, e);
                Changed?.Invoke();
            }
            catch (Exception error)
            {
                Heading.Text = ShellText.Get("Unable to open this app package");
                Status.Text = error.Message + " (" + error.GetType().Name + ", 0x" + error.HResult.ToString("X8") + ")";
            }
            finally { InstallProgress.Visibility = Visibility.Collapsed; }
        }

        private async void Dependencies_Click(object sender, RoutedEventArgs e)
        {
            try
            {
                var picker = new FileOpenPicker();
                foreach (string extension in new[] { ".appx", ".appxbundle", ".msix", ".msixbundle" }) picker.FileTypeFilter.Add(extension);
                var files = await picker.PickMultipleFilesAsync();
                if (files.Count == 0 || m_closed) return;
                m_dependencies = files.Where(file => !file.IsEqual(m_package)).ToList();
                DependencyText.Text = string.Join(", ", m_dependencies.Select(file => file.Name));
            }
            catch (Exception error) { Status.Text = error.Message; }
        }

        private async void Install_Click(object sender, RoutedEventArgs e)
        {
            if (m_running || !m_ready) return;
            if (m_installed) { CloseRequested?.Invoke(); return; }
            bool repackAndSign = RepackAndSign.IsChecked == true;
            bool update = HasUpdate(repackAndSign);
            m_running = true;
            RepackAndSign.IsEnabled = false;

            PackageDetailsScroll.Visibility = Visibility.Visible;
            CancelButton.Content = ShellText.Get("Hide");
            LaunchWhenReady.IsEnabled = false;
            InstallButton.IsEnabled = false;
            SetInstallOptionsEnabled(false);
            InstallProgress.Visibility = Visibility.Visible;
            Heading.Text = update ? ShellText.Format("Updating {0}", PackageTitle) : ShellText.Format("Installing {0}", PackageTitle);
            if (repackAndSign) Status.Text = ShellText.Get("Preparing to repack and sign…");
            try
            {
                string launchNotice = await AppPackageService.InstallAsync(m_package, m_dependencies, Username.Text, Password.Password,
                    TrustLocalCertificate.IsChecked == true, new Progress<string>(message => { if (m_running) Status.Text = message; }),
                    LaunchWhenReady.IsChecked == true, m_preview.IdentityName, m_preview.ApplicationId,
                    repackAndSign, m_preview.Architecture, m_preview.Version, m_preview.OriginalIdentityName, m_preview.OriginalVersion,
                    m_preview.OriginalFamilyName);
                m_installed = true;
                CancelButton.Visibility = Visibility.Collapsed;
                Heading.Text = update ? ShellText.Format("{0} was updated!", PackageTitle) : ShellText.Format("{0} is installed!", PackageTitle);
                Status.Text = string.IsNullOrEmpty(launchNotice) ? ShellText.Get("Installation completed successfully.") : launchNotice;
                InstallButton.Content = ShellText.Get("Close");
                try
                {
                    await App.ServiceProvider.GetRequiredService<AppHelper>().LoadAppsAsync();
                }
                catch (Exception refreshError)
                {
                    factoryos_10x_shell.Services.Helpers.ShellDiagnostics.WriteDebug("App Installer: Start Menu refresh failed: 0x" + refreshError.HResult.ToString("X8"));
                    Status.Text += " The Start Menu app list could not be refreshed.";
                }
            }
            catch (Exception error)
            {
                if (error is LocalPortalConnectionException)
                {

                    await LoopbackHelp.ShowAsync();
                    Status.Text = ShellText.Get("Could not connect to localhost");
                    InstallButton.Content = ShellText.Get("Try again");
                }
                else
                {
                Heading.Text = ShellText.Format("Couldn't install {0}", PackageTitle);
                Status.Text = error.Message + " (0x" + error.HResult.ToString("X8") + ")";
                if (error is UnauthorizedAccessException) { InstallOptions.Visibility = Visibility.Visible; ConnectionOptions.IsOn = true; }
                }
            }
            finally
            {
                Password.Password = string.Empty;
                m_running = false;
                CancelButton.Content = ShellText.Get("Close");
                LaunchWhenReady.IsEnabled = !m_installed && !string.IsNullOrEmpty(m_preview.ApplicationId);
                RepackAndSign.IsEnabled = !m_installed;
                InstallButton.IsEnabled = true;
                SetInstallOptionsEnabled(!m_installed);
                InstallProgress.Visibility = Visibility.Collapsed;
                Changed?.Invoke();
            }
        }

        private void ConnectionOptions_Toggled(object sender, RoutedEventArgs e)
        { if (ConnectionPanel != null) ConnectionPanel.Visibility = ConnectionOptions.IsOn ? Visibility.Visible : Visibility.Collapsed; }
        private void SetInstallOptionsEnabled(bool enabled)
        {
            SetControlsEnabled(InstallOptions, enabled);
        }

        private static void SetControlsEnabled(DependencyObject parent, bool enabled)
        {
            for (int i = 0; i < VisualTreeHelper.GetChildrenCount(parent); i++)
            {
                var child = VisualTreeHelper.GetChild(parent, i);
                if (child is Control control) control.IsEnabled = enabled;
                else SetControlsEnabled(child, enabled);
            }
        }
        private void MoreOptions_Click(object sender, RoutedEventArgs e) => InstallOptions.Visibility =
            InstallOptions.Visibility == Visibility.Visible ? Visibility.Collapsed : Visibility.Visible;

        private static string CapabilityLabel(string name)
        {
            switch (name)
            {
                case "internetClient": return ShellText.Get("Access your Internet connection");
                case "internetClientServer": return ShellText.Get("Access your Internet connection and act as a server");
                case "privateNetworkClientServer": return ShellText.Get("Access your home or work networks");
                case "picturesLibrary": return ShellText.Get("Use your pictures library");
                case "videosLibrary": return ShellText.Get("Use your video library");
                case "musicLibrary": return ShellText.Get("Use your music library");
                case "removableStorage": return ShellText.Get("Use data stored on an external storage device");
                case "microphone": return ShellText.Get("Use your microphone");
                case "webcam": return ShellText.Get("Use your webcam");
                case "runFullTrust": return ShellText.Get("Uses all system resources");
                case "broadFileSystemAccess": return ShellText.Get("Access your file system");
                default: return name;
            }
        }

        private void Maximize_Click(object sender, RoutedEventArgs e)
        {
            var host = VisualTreeHelper.GetParent(this) as Canvas;
            if (host == null) return;
            if (!m_maximized)
            {
                m_restoreBounds = new Rect(Canvas.GetLeft(this), Canvas.GetTop(this), Width, Height);
                Canvas.SetLeft(this, 0); Canvas.SetTop(this, 0);
                Width = host.ActualWidth; Height = host.ActualHeight;
            }
            else
            {
                Canvas.SetLeft(this, m_restoreBounds.X); Canvas.SetTop(this, m_restoreBounds.Y);
                Width = m_restoreBounds.Width; Height = m_restoreBounds.Height;
            }
            m_maximized = !m_maximized;
            string action = ShellText.Get(m_maximized ? "Restore" : "Maximize");
            ToolTipService.SetToolTip(MaximizeButton, action);
            Windows.UI.Xaml.Automation.AutomationProperties.SetName(MaximizeButton, action);
        }
        internal void CloseWindow()
        {
            if (m_running) { Visibility = Visibility.Collapsed; Status.Text = ShellText.Get("Installation continues in the background."); Changed?.Invoke(); return; }
            m_closed = true;
            CloseRequested?.Invoke();
        }
        private void Close_Click(object sender, RoutedEventArgs e) => CloseWindow();
        private void Minimize_Click(object sender, RoutedEventArgs e) { Visibility = Visibility.Collapsed; Changed?.Invoke(); }
        private void Title_PointerPressed(object sender, PointerRoutedEventArgs e)
        {
            var host = VisualTreeHelper.GetParent(this) as Canvas;
            if (host == null || m_maximized || !e.GetCurrentPoint(host).Properties.IsLeftButtonPressed) return;
            m_start = e.GetCurrentPoint(host).Position; m_left = Canvas.GetLeft(this); m_top = Canvas.GetTop(this);
            m_dragging = (sender as UIElement)?.CapturePointer(e.Pointer) == true;
        }
        private void Title_PointerMoved(object sender, PointerRoutedEventArgs e)
        {
            var host = VisualTreeHelper.GetParent(this) as Canvas;
            if (!m_dragging || host == null) return;
            var point = e.GetCurrentPoint(host).Position;
            Canvas.SetLeft(this, Math.Max(0, Math.Min(Math.Max(0, host.ActualWidth - ActualWidth), m_left + point.X - m_start.X)));
            Canvas.SetTop(this, Math.Max(0, Math.Min(Math.Max(0, host.ActualHeight - 36), m_top + point.Y - m_start.Y)));
        }
        private void Title_PointerReleased(object sender, PointerRoutedEventArgs e) { m_dragging = false; (sender as UIElement)?.ReleasePointerCaptures(); }
    }
}
