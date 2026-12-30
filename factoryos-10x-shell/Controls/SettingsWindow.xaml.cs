using System;
using System.Linq;
using System.IO;
using System.Runtime.InteropServices.WindowsRuntime;
using System.Threading.Tasks;
using Windows.Foundation;
using Windows.Security.ExchangeActiveSyncProvisioning;
using Windows.Storage;
using Windows.Storage.Pickers;
using Windows.System.Profile;
using Windows.UI;
using Windows.UI.Xaml;
using Windows.UI.Xaml.Controls;
using Windows.UI.Xaml.Input;
using Windows.UI.Xaml.Media;
using Windows.UI.Xaml.Media.Imaging;
using factoryos_10x_shell.Services.Helpers;
using factoryos_10x_shell.Services.Win32;
using Microsoft.Extensions.DependencyInjection;
using factoryos_10x_shell.Library.Models.InternalData;
using factoryos_10x_shell.Library.Services.WebApps;

namespace factoryos_10x_shell.Controls
{
    public sealed partial class SettingsWindow : UserControl
    {
        private bool m_dragging, m_resizing, m_maximized;
        private WindowResizeCorner m_resizeCorner;
        private bool m_initializing = true;
        private bool m_updatingNavigation;
        private bool m_changingAppIcon;
        private readonly IWebAppService m_webApps;
        private Point m_startPoint;
        private double m_startLeft, m_startTop, m_startWidth, m_startHeight;
        private double m_restoreLeft, m_restoreTop, m_restoreWidth, m_restoreHeight;

        private Canvas m_workspaceHost;
        private void Workspace_SizeChanged(object sender, SizeChangedEventArgs e)
        {
            if (!m_maximized || !(sender is Canvas host)) return;
            Canvas.SetLeft(this, 0); Canvas.SetTop(this, 0);
            Width = host.ActualWidth; Height = host.ActualHeight;
        }

        public SettingsWindow()
        {
            InitializeComponent();
            m_webApps = App.ServiceProvider.GetRequiredService<IWebAppService>();

            HomeTiles.Loaded += (s, e) => UpdateHomeTileLayout();
            HomeTiles.SizeChanged += (s, e) => UpdateHomeTileLayout();
            Loaded += (s, e) => {
                MainPage.CursorStatusChanged -= UpdateCursorHelp;
                MainPage.CursorStatusChanged += UpdateCursorHelp;
                UpdateCursorHelp();
                m_webApps.InstalledApps.CollectionChanged -= InstalledWebApps_CollectionChanged;
                m_webApps.InstalledApps.CollectionChanged += InstalledWebApps_CollectionChanged;
                RefreshWebApps();
                if (m_workspaceHost != null) m_workspaceHost.SizeChanged -= Workspace_SizeChanged;
                m_workspaceHost = VisualTreeHelper.GetParent(this) as Canvas;
                if (m_workspaceHost != null) m_workspaceHost.SizeChanged += Workspace_SizeChanged;
            };
            Unloaded += (s, e) => {
                MainPage.CursorStatusChanged -= UpdateCursorHelp;
                CancelPortalLoad();
                m_webApps.InstalledApps.CollectionChanged -= InstalledWebApps_CollectionChanged;
                if (m_workspaceHost != null) m_workspaceHost.SizeChanged -= Workspace_SizeChanged;
                m_workspaceHost = null;
            };
            DisableNavigationSoundsToggle.IsOn = AppState.Instance.DisableNavigationSounds;
            BackgroundToggle.IsOn = AppState.Instance.IsBgChangeButtonVisible;
            Win32SupportToggle.IsOn = Win32WindowManagerService.Instance.IsAppSupportEnabled;
            if (Windows.ApplicationModel.Package.Current.Id.Architecture == Windows.System.ProcessorArchitecture.X64)
                HostWindowProbePanel.Visibility = Visibility.Visible;
            AutomaticUpdateCheckToggle.IsOn = UpdateCheckService.IsAutomaticCheckEnabled;
            CustomCursorToggle.IsOn = MainPage.IsCustomCursorEnabled;
            UpdateCursorHelp();
            DisableAllLoggingToggle.IsOn = ShellDiagnostics.DisableAllLogging;
            DisableLivePackageTrackingToggle.IsOn = !App.ServiceProvider
                .GetRequiredService<AppHelper>().IsLivePackageTrackingEnabled;
            CurrentVersionText.Text = UpdateCheckService.CurrentVersion.ToString();
            ShellSkinCombo.SelectedIndex = AppState.Instance.UseWindows11Skin ? 1 : 0;
            ShellColorModeCombo.SelectedIndex = (int)AppState.Instance.ShellColorMode;
            ActualThemeChanged += (sender, args) => UpdateDefaultWallpaperPreview();
            TaskbarAutoHideToggle.IsOn = AppState.Instance.TaskbarAutoHide;
            TaskbarAlignmentCombo.SelectedIndex = AppState.Instance.TaskbarAlignLeft ? 1 : 0;
            foreach (int percent in AppState.TaskbarScaleOptions)
                TaskbarScaleCombo.Items.Add(percent == 0 ? ShellText.Get("Automatic") : percent < 0 ? ShellText.Get("Custom") : $"{percent}%");
            TaskbarDensityCombo.SelectedIndex = AppState.Instance.CompactTaskbar ? 1 : 0;
            TaskbarScaleCombo.SelectedIndex = Array.IndexOf(AppState.TaskbarScaleOptions, AppState.Instance.TaskbarScalePercent);
            TaskbarCustomSlider.Value = AppState.Instance.CustomTaskbarScale;
            TaskbarDensityCombo.SelectionChanged += (sender, args) =>
            {
                if (TaskbarDensityCombo.SelectedIndex >= 0)
                    AppState.Instance.CompactTaskbar = TaskbarDensityCombo.SelectedIndex == 1;
            };
            TaskbarScaleCombo.SelectionChanged += (sender, args) =>
            {
                if (TaskbarScaleCombo.SelectedIndex >= 0)
                    AppState.Instance.TaskbarScalePercent = AppState.TaskbarScaleOptions[TaskbarScaleCombo.SelectedIndex];
            };
            TaskbarCustomSlider.ValueChanged += (sender, args) =>
                AppState.Instance.CustomTaskbarScale = (int)Math.Round(args.NewValue);
            Loaded += (sender, args) =>
            {
                AppState.Instance.TaskbarPreferencesChanged += UpdateTaskbarScalePreview;
                UpdateTaskbarScalePreview();
            };
            Unloaded += (sender, args) => AppState.Instance.TaskbarPreferencesChanged -= UpdateTaskbarScalePreview;
            TaskbarSizeCombo.SelectedIndex = (int)AppState.Instance.TaskbarSize;
            TaskbarSearchModeCombo.SelectedIndex = (int)AppState.Instance.Windows11TaskbarSearchMode;
            UpdateTaskbarSearchSetting();
            m_initializing = false;
            PopulateDeviceInformation();
            InitializeModernSettings();
        }

        private void UpdateHomeTileLayout()
        {
            var panel = HomeTiles.ItemsPanelRoot as ItemsWrapGrid;
            double availableWidth = HomeTiles.ActualWidth;
            if (panel == null || availableWidth <= 0) return;

            int columns = Math.Max(1, Math.Min(3, (int)(availableWidth / 280)));
            panel.MaximumRowsOrColumns = columns;
            panel.ItemWidth = availableWidth / columns;
        }

        public void Open()
        {
            bool opening = Visibility != Visibility.Visible;
            Visibility = Visibility.Visible;
            AppState.Instance.SetSettingsWindowState(true, false);
            AppState.Instance.ActivateSettings();
            if (opening)
            {
                UpdateDefaultWallpaperPreview();
                if (modern && modernPage == null)
                {
                    if (modernSection == "Home") RefreshPairedDevices();
                    if (modernSection == "Home" || modernSection == "System") RefreshConnectionSummary();
                }
                BeginPortalLoad();
            }
        }
        public void CloseFromTaskView() => Close();
        private void Close() { CancelPortalLoad(); Visibility = Visibility.Collapsed; AppState.Instance.SetSettingsWindowState(false, false); ShowHome(); }
        private void Close_Click(object sender, RoutedEventArgs e) => Close();
        private void Minimize_Click(object sender, RoutedEventArgs e) { CancelPortalLoad(); Visibility = Visibility.Collapsed; AppState.Instance.SetSettingsWindowState(true, true); }
        private void Root_PointerPressed(object sender, PointerRoutedEventArgs e) => AppState.Instance.ActivateSettings();
        private void Maximize_Click(object sender, RoutedEventArgs e)
        {
            Canvas host = VisualTreeHelper.GetParent(this) as Canvas; if (host == null) return;
            if (!m_maximized) { m_restoreLeft = Canvas.GetLeft(this); m_restoreTop = Canvas.GetTop(this); m_restoreWidth = Width; m_restoreHeight = Height; Canvas.SetLeft(this, 0); Canvas.SetTop(this, 0); Width = host.ActualWidth; Height = host.ActualHeight; m_maximized = true; }
            else { Canvas.SetLeft(this, m_restoreLeft); Canvas.SetTop(this, m_restoreTop); Width = m_restoreWidth; Height = m_restoreHeight; m_maximized = false; }
        }
        private void TitleBar_PointerPressed(object sender, PointerRoutedEventArgs e) { if (m_maximized) return; m_dragging = true; m_startPoint = e.GetCurrentPoint(VisualTreeHelper.GetParent(this) as UIElement).Position; m_startLeft = Canvas.GetLeft(this); m_startTop = Canvas.GetTop(this); TitleBar.CapturePointer(e.Pointer); }
        private void TitleBar_PointerMoved(object sender, PointerRoutedEventArgs e) { if (!m_dragging) return; Point p = e.GetCurrentPoint(VisualTreeHelper.GetParent(this) as UIElement).Position; Canvas.SetLeft(this, Math.Max(0, m_startLeft + p.X - m_startPoint.X)); Canvas.SetTop(this, Math.Max(0, m_startTop + p.Y - m_startPoint.Y)); }
        private void TitleBar_PointerReleased(object sender, PointerRoutedEventArgs e) { m_dragging = false; TitleBar.ReleasePointerCaptures(); }
        private void ResizeGrip_PointerPressed(object sender, PointerRoutedEventArgs e)
        {
            if (m_maximized) return;
            if (m_resizing || !WindowResize.TryCapture(sender, e)) return;
            AppState.Instance.ActivateSettings();
            m_resizing = true;
            m_resizeCorner = WindowResize.CornerFromTag((sender as FrameworkElement)?.Tag);
            m_startPoint = e.GetCurrentPoint(WindowResize.CoordinateSpace(this)).Position;
            m_startLeft = Canvas.GetLeft(this);
            m_startTop = Canvas.GetTop(this);
            m_startWidth = Width;
            m_startHeight = Height;
            e.Handled = true;
        }
        private void ResizeGrip_PointerMoved(object sender, PointerRoutedEventArgs e) { if (m_resizing) { Rect bounds = WindowResize.Calculate(m_resizeCorner, m_startPoint, e.GetCurrentPoint(WindowResize.CoordinateSpace(this)).Position, new Rect(m_startLeft, m_startTop, m_startWidth, m_startHeight), 720, 480); Canvas.SetLeft(this, bounds.X); Canvas.SetTop(this, bounds.Y); Width = bounds.Width; Height = bounds.Height; } }
        private void ResizeGrip_PointerReleased(object sender, PointerRoutedEventArgs e) { m_resizing = false; (sender as UIElement)?.ReleasePointerCaptures(); }

        private void System_Click(object sender, RoutedEventArgs e) { OpenDetail("System", DisplayNav.IsEnabled ? "Display" : "About"); }
        private void Network_Click(object sender, RoutedEventArgs e) { OpenDetail("Network & Internet", "Status"); }
        private void Personalization_Click(object sender, RoutedEventArgs e) => OpenPersonalization();

        internal void OpenPersonalization() => OpenDetail("Personalization", "Background");
        private void Language_Click(object sender, RoutedEventArgs e) =>
            OpenDetail("Time & Language", "Language settings");

        private bool loadingLanguages;
        private void LoadLanguages()
        {
            loadingLanguages = true;
            try
            {
                var code = ShellText.PreferredLanguage;
                DisplayLanguageCombo.Items.Clear();
                foreach (var pair in ShellText.Languages().OrderBy(item => item.Value.GetString()))
                {
                    var option = new ComboBoxItem { Content = pair.Value.GetString(), Tag = pair.Key };
                    DisplayLanguageCombo.Items.Add(option);
                    if (pair.Key == code) DisplayLanguageCombo.SelectedItem = option;
                }
                LanguageRestartHint.Visibility = code == ShellText.Language ? Visibility.Collapsed : Visibility.Visible;
            }
            finally { loadingLanguages = false; }
        }

        private void DisplayLanguage_Changed(object sender, SelectionChangedEventArgs e)
        {
            if (loadingLanguages || m_initializing || !(DisplayLanguageCombo.SelectedItem is ComboBoxItem item)) return;
            var code = (string)item.Tag;
            ShellText.PreferredLanguage = code;
            LanguageRestartHint.Visibility = code == ShellText.Language ? Visibility.Collapsed : Visibility.Visible;
        }

        private void Accounts_Click(object sender, RoutedEventArgs e)
        {
            OpenDetail("Accounts", "Users");
            AccountStatus.Text = "";
            RefreshUser();
        }

        private void ClearPasswords()
        {
            CurrentSecret.Password = NewSecret.Password = ConfirmSecret.Password = "";
        }

        private void RefreshUser()
        {
            ClearPasswords();
            var profile = LocalProfile.Current;
            bool protectedAccount = profile != null && !LocalProfile.PasswordDisabled(profile);
            ProfileName.Text = profile?["Name"] as string ?? ShellText.Get("Create a profile");
            ProfilePhoto.Fill = LocalProfile.Photo();
            ChoosePhoto.Visibility = profile == null ? Visibility.Collapsed : Visibility.Visible;
            NewUserName.Visibility = profile == null ? Visibility.Visible : Visibility.Collapsed;
            CurrentSecret.Visibility = DisableSecret.Visibility = protectedAccount ? Visibility.Visible : Visibility.Collapsed;
            PasswordHeading.Text = protectedAccount ? ShellText.Get("Password") : ShellText.Get("Set a password");
            SaveSecret.Content = profile == null ? ShellText.Get("Create account") : protectedAccount ? ShellText.Get("Change password") : ShellText.Get("Set password");
        }

        private async void ChoosePhoto_Click(object sender, RoutedEventArgs e)
        {
            ChoosePhoto.IsEnabled = false;
            AccountStatus.Text = "";
            try
            {
                var picker = new FileOpenPicker { SuggestedStartLocation = PickerLocationId.PicturesLibrary };
                picker.FileTypeFilter.Add(".png");
                var file = await picker.PickSingleFileAsync();
                if (file == null) return;
                await LocalProfile.SetPhotoAsync(file);
                ProfilePhoto.Fill = LocalProfile.Photo();
            }
            catch (Exception) { AccountStatus.Text = ShellText.Get("Could not load this picture. Choose a valid PNG file."); }
            finally { ChoosePhoto.IsEnabled = true; }
        }

        private async void SaveSecret_Click(object sender, RoutedEventArgs e)
        {
            if (!PasswordForm.IsEnabled) return;
            var profile = LocalProfile.Current;
            string name = profile?["Name"] as string ?? NewUserName.Text.Trim();
            string current = CurrentSecret.Password;
            string password = NewSecret.Password;
            bool disable = sender == DisableSecret;
            if (name.Length == 0) { AccountStatus.Text = ShellText.Get("Enter a user name."); return; }
            if (!disable && (password.Length == 0 || password != ConfirmSecret.Password))
            {
                AccountStatus.Text = ShellText.Get("Enter a new password and confirm it in both fields.");
                return;
            }
            PasswordForm.IsEnabled = false;
            ClearPasswords();
            AccountStatus.Text = ShellText.Get("Saving...");
            try
            {
                if (profile != null && !LocalProfile.PasswordDisabled(profile) &&
                    !await System.Threading.Tasks.Task.Run(() => LocalProfile.Verify(profile, current)))
                {
                    AccountStatus.Text = ShellText.Get("The current password is incorrect.");
                    return;
                }
                var updated = disable
                    ? new ApplicationDataCompositeValue { ["Name"] = name, ["PasswordDisabled"] = true }
                    : await System.Threading.Tasks.Task.Run(() => LocalProfile.Create(name, password));
                LocalProfile.Save(updated);
                RefreshUser();
                AccountStatus.Text = disable ? ShellText.Get("Password disabled.") : ShellText.Get("Password saved.");
            }
            catch (Exception) { AccountStatus.Text = ShellText.Get("Could not save your account settings."); }
            finally { PasswordForm.IsEnabled = true; }
        }

        private async void Apps_Click(object sender, RoutedEventArgs e)
        {
            await m_webApps.InitializeAsync();
            OpenDetail("Apps", "Apps");
        }

        private void WebAppsList_SelectionChanged(object sender, SelectionChangedEventArgs e)
        {
            foreach (var removed in e.RemovedItems) SetAppRowExpanded(removed, false);
            foreach (var added in e.AddedItems) SetAppRowExpanded(added, true);
            WebAppStatus.Text = string.Empty;
        }

        private void InstalledWebApps_CollectionChanged(object sender, System.Collections.Specialized.NotifyCollectionChangedEventArgs e) => RefreshWebApps();
        private void WebAppSearch_TextChanged(object sender, TextChangedEventArgs e) => RefreshWebApps();
        private void WebAppSort_SelectionChanged(object sender, SelectionChangedEventArgs e) => RefreshWebApps();

        private void RefreshWebApps()
        {
            if (m_webApps == null || WebAppsList == null || WebAppCount == null) return;
            var selected = WebAppsList.SelectedItem;
            string query = WebAppSearch.Text.Trim();
            var apps = m_webApps.InstalledApps.Where(app => string.IsNullOrEmpty(query)
                || (app.Name ?? string.Empty).IndexOf(query, StringComparison.OrdinalIgnoreCase) >= 0
                || ShellText.ContainsText(app.Name ?? string.Empty, query)
                || (app.StartUri ?? string.Empty).IndexOf(query, StringComparison.OrdinalIgnoreCase) >= 0);
            var comparer = StringComparer.Create(ShellText.FormattingCulture, true);
            var sorted = WebAppSort.SelectedIndex == 1
                ? apps.OrderByDescending(app => app.Name, comparer).ToList()
                : apps.OrderBy(app => app.Name, comparer).ToList();
            WebAppsList.ItemsSource = sorted;
            if (selected is WebAppDefinition previous && sorted.Contains(previous)) WebAppsList.SelectedItem = previous;
            WebAppCount.Text = ShellText.Format(sorted.Count == 1 ? "{0} app found" : "{0} apps found", sorted.Count);
        }

        private static FrameworkElement FindAppActions(DependencyObject root)
        {
            if (root is FrameworkElement element && element.Name == "AppRowActions") return element;
            for (int i = 0; i < VisualTreeHelper.GetChildrenCount(root); i++)
            {
                var found = FindAppActions(VisualTreeHelper.GetChild(root, i));
                if (found != null) return found;
            }
            return null;
        }

        private void SetAppRowExpanded(object item, bool expanded)
        {
            var container = WebAppsList.ContainerFromItem(item) as ListViewItem;
            var actions = container == null ? null : FindAppActions(container);
            if (actions != null) actions.Visibility = expanded ? Visibility.Visible : Visibility.Collapsed;
        }

        private void AppRowActions_Loaded(object sender, RoutedEventArgs e)
        {
            if (sender is FrameworkElement actions)
                actions.Visibility = Equals(actions.DataContext, WebAppsList.SelectedItem) ? Visibility.Visible : Visibility.Collapsed;
        }

        private void UninstallWebApp_Click(object sender, RoutedEventArgs e)
        {
            if (!((sender as FrameworkElement)?.DataContext is WebAppDefinition app)) return;
            var windows = App.ServiceProvider.GetRequiredService<IWindowManagerService>();
            foreach (var window in windows.Windows.Where(window => window.App.Id == app.Id).ToList())
                windows.Close(window);
            m_webApps.Uninstall(app);
        }

        private async void ChangeWebAppIcon_Click(object sender, RoutedEventArgs e)
        {
            if (m_changingAppIcon || !((sender as FrameworkElement)?.DataContext is WebAppDefinition app)) return;
            var button = (Button)sender;
            m_changingAppIcon = true;
            button.IsEnabled = false;
            WebAppStatus.Text = string.Empty;
            try
            {
                var picker = new FileOpenPicker { SuggestedStartLocation = PickerLocationId.PicturesLibrary };
                foreach (string extension in new[] { ".ico", ".png", ".jpg", ".jpeg", ".bmp", ".gif", ".tif", ".tiff", ".webp" })
                    picker.FileTypeFilter.Add(extension);
                StorageFile file = await picker.PickSingleFileAsync();
                if (file != null) await m_webApps.ChangeIconAsync(app, file);
            }
            catch
            {
                if (WebAppsList.SelectedItem == app)
                    WebAppStatus.Text = ShellText.Get("Couldn't use that file as an app icon.");
            }
            finally
            {
                m_changingAppIcon = false;
                button.IsEnabled = true;
            }
        }
        private void UpdateSecurity_Click(object sender, RoutedEventArgs e) { OpenDetail("Update & Security", "Windows Update"); }
        private void SettingsBack_Click(object sender, RoutedEventArgs e)
        {
            if (modern && modernSection != "Home")
                ShowModernSection(modernPage == null ? "Home" : modernSection);
            else ShowHome();
        }
        private void ShellSkin_Changed(object sender, SelectionChangedEventArgs e)
        {
            if (m_initializing || !(sender is ComboBox combo) || combo.SelectedIndex < 0) return;
            AppState.Instance.UseWindows11Skin = combo.SelectedIndex == 1;
            UpdateDefaultWallpaperPreview();
            UpdateTaskbarSearchSetting();
        }

        private void ShellColorMode_Changed(object sender, SelectionChangedEventArgs e)
        {
            if (!m_initializing && ShellColorModeCombo.SelectedIndex >= 0)
                AppState.Instance.ShellColorMode = (ElementTheme)ShellColorModeCombo.SelectedIndex;
        }

        private void UpdateDefaultWallpaperPreview()
        {
            if (string.IsNullOrWhiteSpace(ApplicationData.Current.LocalSettings.Values["backgroundImagePath"] as string))
                WallpaperPreview.Source = new BitmapImage(new Uri(AppState.Instance.DefaultWallpaper(ActualTheme)));
        }

        private void UpdateTaskbarScalePreview()
        {
            var state = AppState.Instance;
            if (!state.UseWindows11Skin) return;
            int percent = state.TaskbarScalePercent;
            TaskbarCustomSlider.Visibility = percent < 0 ? Visibility.Visible : Visibility.Collapsed;
            double scale = percent == 0 ? state.TaskbarPixelsPerUnit * 100 : percent < 0 ? state.CustomTaskbarScale : percent;
            TaskbarScalePreview.Text = ShellText.Format("{0}% - {1} px high", scale.ToString("0.##"), state.TaskbarHeightInPixels.ToString("0"));
        }

        private void UpdateTaskbarSearchSetting()
        {
            Windows11TaskbarSizing.Visibility = AppState.Instance.UseWindows11Skin ? Visibility.Visible : Visibility.Collapsed;
            TaskbarSizeCombo.Visibility = AppState.Instance.UseWindows11Skin ? Visibility.Collapsed : Visibility.Visible;
            UpdateTaskbarScalePreview();
            TaskbarSearchModeCombo.Visibility = AppState.Instance.UseWindows11Skin
                ? Visibility.Visible : Visibility.Collapsed;
        }

        private void TaskbarSearchMode_Changed(object sender, SelectionChangedEventArgs e)
        {
            if (!m_initializing && TaskbarSearchModeCombo.SelectedIndex >= 0)
                AppState.Instance.Windows11TaskbarSearchMode = (TaskbarSearchMode)TaskbarSearchModeCombo.SelectedIndex;
        }

        private void TaskbarSize_Changed(object sender, SelectionChangedEventArgs e)
        {
            if (!m_initializing && TaskbarSizeCombo.SelectedIndex >= 0)
                AppState.Instance.TaskbarSize = (TaskbarSizeMode)TaskbarSizeCombo.SelectedIndex;
        }

        private void DisableNavigationSounds_Toggled(object sender, RoutedEventArgs e)
        {
            if (!m_initializing)
                AppState.Instance.DisableNavigationSounds = DisableNavigationSoundsToggle.IsOn;
        }

        private void TaskbarAutoHide_Toggled(object sender, RoutedEventArgs e)
        { if (!m_initializing) AppState.Instance.TaskbarAutoHide = TaskbarAutoHideToggle.IsOn; }
        private void TaskbarAlignment_Changed(object sender, SelectionChangedEventArgs e)
        { if (!m_initializing) AppState.Instance.TaskbarAlignLeft = TaskbarAlignmentCombo.SelectedIndex == 1; }

        private void ShowHome()
        {
            ClearPasswords();
            if (modern) { ShowModernSection("Home"); return; }
            HomePage.Visibility = Visibility.Visible;
            if (Visibility == Visibility.Visible && DetailPage.Visibility == Visibility.Visible)
                SystemHomeTile.Focus(FocusState.Programmatic);
            SettingsBackButton.Visibility = Visibility.Collapsed;
            DetailPage.Visibility = Visibility.Collapsed;
            TitleText.Text = ShellText.Get("Settings");
            SelectNavigationItem("Home");
        }
        private void OpenDetail(string section, string page)
        {
            if (modern) ShowModernDetail(section, page);
            bool enteringFromHome = HomePage.Visibility == Visibility.Visible;
            SettingsBackButton.Visibility = Visibility.Visible;
            DetailPage.Visibility = Visibility.Visible;
            SectionTitle.Tag = section;
            SectionTitle.Text = ShellText.Get(section);
            TitleText.Text = ShellText.Get("Settings");
            bool system = section == "System";
            bool updateSecurity = section == "Update & Security";
            SystemNavigation.Visibility = system ? Visibility.Visible : Visibility.Collapsed;
            NetworkNavigation.Visibility = section == "Network & Internet" ? Visibility.Visible : Visibility.Collapsed;
            UpdateSecurityNavigation.Visibility = updateSecurity ? Visibility.Visible : Visibility.Collapsed;
            LanguageNavigation.Visibility = section == "Time & Language" ? Visibility.Visible : Visibility.Collapsed;
            AccountsNavigation.Visibility = section == "Accounts" ? Visibility.Visible : Visibility.Collapsed;
            AppsNavigation.Visibility = section == "Apps" ? Visibility.Visible : Visibility.Collapsed;
            PersonalizationNavigation.Visibility = section == "Personalization" ? Visibility.Visible : Visibility.Collapsed;
            SelectDetail(page);
            SelectNavigationItem(page);
            if (enteringFromHome && Visibility == Visibility.Visible)
                SettingsBackButton.Focus(FocusState.Programmatic);
            HomePage.Visibility = Visibility.Collapsed;
        }
        private void SettingsNavigation_SelectionChanged(object sender, SelectionChangedEventArgs e)
        {
            if (m_updatingNavigation) return;

            var navigation = sender as ListView;
            var item = navigation?.SelectedItem as ListViewItem;
            string page = item?.Tag as string;
            if (string.IsNullOrEmpty(page)) return;

            m_updatingNavigation = true;
            try
            {
                ClearOtherNavigationSelections(navigation);
            }
            finally
            {
                m_updatingNavigation = false;
            }

            if (page == "Home")
            {
                ShowHome();
                return;
            }

            SelectDetail(page);
        }
        private void SelectNavigationItem(string page)
        {
            ListView navigation = page == "Home"
                ? HomeNavigation
                : page == "Language settings" ? LanguageNavigation
                : page == "Users" ? AccountsNavigation
                : page == "Apps" ? AppsNavigation
                : page == "Status" ? NetworkNavigation
                : page == "About" || page == "Debug" || IsPortalSystemPage(page)
                    ? SystemNavigation
                    : page == "Windows Update" || page == "For developers"
                        ? UpdateSecurityNavigation
                        : PersonalizationNavigation;

            m_updatingNavigation = true;
            try
            {
                ClearOtherNavigationSelections(navigation);
                navigation.SelectedItem = null;
                foreach (object entry in navigation.Items)
                {
                    var item = entry as ListViewItem;
                    if (item?.Tag as string == page)
                    {
                        navigation.SelectedItem = item;
                        break;
                    }
                }
            }
            finally
            {
                m_updatingNavigation = false;
            }
        }
        private void ClearOtherNavigationSelections(ListView activeNavigation)
        {
            if (HomeNavigation != activeNavigation) HomeNavigation.SelectedItem = null;
            if (PersonalizationNavigation != activeNavigation) PersonalizationNavigation.SelectedItem = null;
            if (SystemNavigation != activeNavigation) SystemNavigation.SelectedItem = null;
            if (UpdateSecurityNavigation != activeNavigation) UpdateSecurityNavigation.SelectedItem = null;
            if (LanguageNavigation != activeNavigation) LanguageNavigation.SelectedItem = null;
            if (AccountsNavigation != activeNavigation) AccountsNavigation.SelectedItem = null;
            if (AppsNavigation != activeNavigation) AppsNavigation.SelectedItem = null;
            if (NetworkNavigation != activeNavigation) NetworkNavigation.SelectedItem = null;
        }
        private void SelectDetail(string page)
        {
            BackgroundPanel.Visibility = page == "Background" ? Visibility.Visible : Visibility.Collapsed;
            ColorsPanel.Visibility = page == "Colors" ? Visibility.Visible : Visibility.Collapsed;
            LauncherPanel.Visibility = page == "Launcher" ? Visibility.Visible : Visibility.Collapsed;
            MousePanel.Visibility = page == "Mouse" ? Visibility.Visible : Visibility.Collapsed;
            ThemesPanel.Visibility = page == "Themes" ? Visibility.Visible : Visibility.Collapsed;
            TaskbarPanel.Visibility = page == "Taskbar" ? Visibility.Visible : Visibility.Collapsed;
            AboutPanel.Visibility = page == "About" ? Visibility.Visible : Visibility.Collapsed;
            DebugPanel.Visibility = page == "Debug" ? Visibility.Visible : Visibility.Collapsed;
            WindowsUpdatePanel.Visibility = page == "Windows Update" ? Visibility.Visible : Visibility.Collapsed;
            ForDevelopersPanel.Visibility = page == "For developers" ? Visibility.Visible : Visibility.Collapsed;
            LanguagePanel.Visibility = page == "Language settings" ? Visibility.Visible : Visibility.Collapsed;
            if (page == "Language settings") LoadLanguages();
            UsersPanel.Visibility = page == "Users" ? Visibility.Visible : Visibility.Collapsed;
            AppsPanel.Visibility = page == "Apps" ? Visibility.Visible : Visibility.Collapsed;
            DetailTitle.Tag = page;
            DetailTitle.Text = ShellText.Get(page == "Apps" ? "Apps & features" : page);
            UpdatePortalPage(page);
        }
        private async void CheckForUpdates_Click(object sender, RoutedEventArgs e)
        {
            CheckForUpdatesButton.IsEnabled = false;
            UpdateStatusText.Text = ShellText.Get("Checking for updates...");
            try
            {
                UpdateCheckResult result = await UpdateCheckService.CheckAsync(true);
                switch (result.Status)
                {
                    case UpdateCheckStatus.UpdateAvailable:
                        UpdateStatusText.Text = ShellText.Format("Version {0} is available.", result.AvailableVersion);
                        break;
                    case UpdateCheckStatus.UpToDate:
                        UpdateStatusText.Text = ShellText.Get("You're up to date.");
                        break;
                    default:
                        UpdateStatusText.Text = ShellText.Get("We couldn't check for updates. Check your internet connection and try again.");
                        break;
                }
            }
            finally
            {
                CheckForUpdatesButton.IsEnabled = true;
            }
        }

        private void AutomaticUpdateCheckToggle_Toggled(object sender, RoutedEventArgs e)
        {
            if (!m_initializing)
                UpdateCheckService.IsAutomaticCheckEnabled = AutomaticUpdateCheckToggle.IsOn;
        }

        private void PopulateDeviceInformation()
        {
            var version = AnalyticsInfo.VersionInfo;
            bool isXbox = string.Equals(version.DeviceFamily, "Windows.Xbox", StringComparison.OrdinalIgnoreCase);
            string productName = null;
            string sku = null;
            string manufacturer = null;
            string friendlyName = null;
            string operatingSystem = null;

            try
            {
                var device = new EasClientDeviceInformation();
                productName = device.SystemProductName;
                sku = device.SystemSku;
                manufacturer = device.SystemManufacturer;
                friendlyName = device.FriendlyName;
                operatingSystem = device.OperatingSystem;
            }
            catch { }

            string model = FirstAvailable(sku, productName);
            string deviceName = isXbox ? DescribeXbox(model, productName, sku) : FirstAvailable(friendlyName, model, "Windows device");
            DeviceNameValue.Text = deviceName;
            ManufacturerValue.Text = FirstAvailable(manufacturer, isXbox ? "Microsoft Corporation" : null, "Unknown");
            ModelValue.Text = FirstAvailable(model, isXbox ? deviceName : null, "Unknown");
            SystemTypeValue.Text = isXbox ? "Xbox / Windows UWP" : string.Format("{0} / Windows UWP", version.DeviceFamily);

            ulong familyVersion;
            ulong.TryParse(version.DeviceFamilyVersion, out familyVersion);
            ushort major = (ushort)(familyVersion >> 48);
            ushort minor = (ushort)(familyVersion >> 32);
            ushort build = (ushort)(familyVersion >> 16);
            ushort revision = (ushort)familyVersion;
            string windowsName = major == 10 ? "Windows 10" : string.Format("Windows {0}.{1}", major, minor);
            EditionValue.Text = isXbox ? windowsName + " / XboxOS" : FirstAvailable(operatingSystem, windowsName);
            BuildValue.Text = string.Format("{0}.{1}.{2}.{3}", major, minor, build, revision);
        }

        private static string DescribeXbox(string model, string productName, string sku)
        {
            string identifier = string.Format("{0} {1} {2}", model, productName, sku).ToLowerInvariant();
            if (identifier.Contains("series x") || identifier.Contains("anaconda")) return "Xbox Series X";
            if (identifier.Contains("series s") || identifier.Contains("lockhart")) return "Xbox Series S";
            if (identifier.Contains("one x")) return "Xbox One X";
            if (identifier.Contains("one s")) return "Xbox One S";
            if (identifier.Contains("xbox one")) return "Xbox One";
            return FirstAvailable(productName, sku, model, "Xbox");
        }

        private static string FirstAvailable(params string[] values)
        {
            foreach (string value in values)
                if (!string.IsNullOrWhiteSpace(value)) return value;
            return string.Empty;
        }
        private void Wallpaper_Click(object sender, RoutedEventArgs e) { string uri = (sender as FrameworkElement)?.Tag as string; if (!string.IsNullOrWhiteSpace(uri)) SetWallpaper(uri); }
        private async void BrowseWallpaper_Click(object sender, RoutedEventArgs e)
        {
            var picker = new FileOpenPicker { SuggestedStartLocation = PickerLocationId.PicturesLibrary }; picker.FileTypeFilter.Add(".jpg"); picker.FileTypeFilter.Add(".jpeg"); picker.FileTypeFilter.Add(".png");
            StorageFile file = await picker.PickSingleFileAsync(); if (file != null) SetWallpaper(file.Path);
        }
        private void SetWallpaper(string uri)
        {
            ApplicationData.Current.LocalSettings.Values["backgroundImagePath"] = uri;
            WallpaperPreview.Source = new BitmapImage(new Uri(uri));
            AppState.Instance.RequestWallpaper(uri);
        }
        private void Accent_Click(object sender, RoutedEventArgs e)
        {
            string color = (sender as FrameworkElement)?.Tag as string; if (string.IsNullOrEmpty(color)) return;
            ApplicationData.Current.LocalSettings.Values["CoreShell.AccentColor"] = color;
        }
        private void LauncherSize_Click(object sender, RoutedEventArgs e) => ApplicationData.Current.LocalSettings.Values["CoreShell.LauncherSize"] = (sender as FrameworkElement)?.Tag as string;
        private void BackgroundToggle_Toggled(object sender, RoutedEventArgs e) { if (!m_initializing) { AppState.Instance.IsBgChangeButtonVisible = BackgroundToggle.IsOn; ApplicationData.Current.LocalSettings.Values["IsBgChangeButtonVisible"] = BackgroundToggle.IsOn; } }
        private void CustomCursorToggle_Toggled(object sender, RoutedEventArgs e)
        {
            if (m_initializing) return;
            MainPage.SetCustomCursorEnabled(CustomCursorToggle.IsOn);
            UpdateCursorHelp();
        }

        private void UpdateCursorHelp()
        {
            if (CursorHelp == null || Windows.System.Profile.AnalyticsInfo.VersionInfo.DeviceFamily != "Windows.Xbox") return;
            CursorHelp.Text = CustomCursorToggle.IsOn
                ? ShellText.Get(MainPage.CursorStatus ?? "Move the mouse to activate the Desktop Mode pointer.")
                : ShellText.Get("Turn this option on to use the Desktop Mode pointer.");
        }
        private void ReplayOobe_Click(object sender, RoutedEventArgs e)
        {
            if ((Window.Current.Content as Frame)?.Content is MainPage shell)
                shell.ReplayOobe(() =>
                {
                    m_initializing = true;
                    ShellSkinCombo.SelectedIndex = AppState.Instance.UseWindows11Skin ? 1 : 0;
                    ShellColorModeCombo.SelectedIndex = (int)AppState.Instance.ShellColorMode;
                    TaskbarAlignmentCombo.SelectedIndex = AppState.Instance.TaskbarAlignLeft ? 1 : 0;
                    m_initializing = false;
                    UpdateTaskbarSearchSetting();
                    UpdateDefaultWallpaperPreview();
                    ReplayOobeButton.Focus(FocusState.Programmatic);
                });
        }

        private void DisableAllLoggingToggle_Toggled(object sender, RoutedEventArgs e)
        {
            if (!m_initializing) ShellDiagnostics.DisableAllLogging = DisableAllLoggingToggle.IsOn;
        }

        private void DisableLivePackageTrackingToggle_Toggled(object sender, RoutedEventArgs e)
        {
            if (!m_initializing)
                App.ServiceProvider.GetRequiredService<AppHelper>().IsLivePackageTrackingEnabled =
                    !DisableLivePackageTrackingToggle.IsOn;
        }
        private async void HostWindowProbe_Click(object sender, RoutedEventArgs e)
        {
            HostWindowProbeButton.IsEnabled = false;
            HostWindowPreview.Visibility = Visibility.Collapsed;
            HostWindowPreview.Source = null;
            HostWindowProbeStatus.Text = ShellText.Get("Testing the native window...");
            try
            {
                var probe = Win32Bridge.RuntimeHost.RunHostWindowProbeAsync().AsTask();
                if (await Task.WhenAny(probe, Task.Delay(TimeSpan.FromSeconds(12))) != probe)
                {
                    HostWindowProbeStatus.Text = ShellText.Get("Still waiting for the host window thread.");
                    if (ShellDiagnostics.IsLoggingEnabled)
                        HostWindowProbeStatus.Text += "\nLocalState\\Win32Bridge-host-window.log";
                }
                var result = await probe;
                HostWindowProbeStatus.Text = result.Summary;
                if (result.Width > 0 && result.Height > 0)
                {
                    var pixels = result.GetPixels();
                    var bitmap = new WriteableBitmap(result.Width, result.Height);
                    using (var stream = bitmap.PixelBuffer.AsStream())
                        stream.Write(pixels, 0, pixels.Length);
                    bitmap.Invalidate();
                    HostWindowPreview.Source = bitmap;
                    HostWindowPreview.Visibility = Visibility.Visible;
                    HostWindowProbeStatus.Text += $"\nWM_PRINT · {result.Width} × {result.Height}";
                }
            }
            catch (Exception error)
            {
                HostWindowProbeStatus.Text = $"Win32Bridge (0x{error.HResult:X8}) {error.Message}";
            }
            finally
            {
                HostWindowProbeButton.IsEnabled = true;
            }
        }

        private void Win32SupportToggle_Toggled(object sender, RoutedEventArgs e) { if (!m_initializing) Win32WindowManagerService.Instance.IsAppSupportEnabled = Win32SupportToggle.IsOn; }
    }
}
