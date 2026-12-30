using System;
using System.Collections.Generic;
using System.Linq;
using Windows.Devices.Bluetooth;
using DeviceInformation = Windows.Devices.Enumeration.DeviceInformation;
using Windows.Networking.Connectivity;
using Windows.UI;
using Windows.UI.Xaml;
using Windows.UI.Xaml.Controls;
using Windows.UI.Xaml.Data;
using Windows.UI.Xaml.Media;
using Windows.UI.Xaml.Media.Animation;
using Windows.UI.Xaml.Media.Imaging;
using factoryos_10x_shell.Services.Helpers;

namespace factoryos_10x_shell.Controls
{
    public sealed partial class SettingsWindow
    {
        private bool modern;
        private string modernSection = "Home";
        private string modernPage;
        private Storyboard pageRefresh;
        private readonly Dictionary<string, ListView> sections = new Dictionary<string, ListView>();
        private readonly Dictionary<string, string> descriptions = new Dictionary<string, string>
        {
            ["Display"] = "Monitors, brightness, display settings",
            ["Sound"] = "Volume, output, navigation sounds",
            ["Power & sleep"] = "Power settings for this device",
            ["About"] = "Device specifications, system type and version",
            ["Debug"] = "Diagnostics, logging and setup",
            ["Language settings"] = "Desktop Mode display language",
            ["Users"] = "Profile picture and password",
            ["Apps"] = "Manage installed Web Apps",
            ["Taskbar"] = "Alignment, size, search and auto-hide",
            ["Themes"] = "Windows 11 or Windows 10X",
            ["Colors"] = "Light and dark modes",
            ["Background"] = "Choose a desktop wallpaper"
        };

        private void InitializeModernSettings()
        {
            sections.Add("System", SystemNavigation);
            sections.Add("Network & Internet", NetworkNavigation);
            sections.Add("Personalization", PersonalizationNavigation);
            sections.Add("Apps", AppsNavigation);
            sections.Add("Accounts", AccountsNavigation);
            sections.Add("Time & Language", LanguageNavigation);
            sections.Add("Update & Security", UpdateSecurityNavigation);
            Loaded += (s, e) =>
            {
                AppState.Instance.ShellSkinChanged += ApplySettingsSkin;
                LocalProfile.Changed += RefreshModernProfile;
                ApplySettingsSkin();
            };
            Unloaded += (s, e) =>
            {
                pageRefresh?.Stop();
                AppState.Instance.ShellSkinChanged -= ApplySettingsSkin;
                LocalProfile.Changed -= RefreshModernProfile;
            };
            SizeChanged += (s, e) => ResizeModernSettings();
            ActualThemeChanged += (s, e) => { if (modern) RefreshModernColors(); };
        }

        private void RefreshModernProfile()
        {
            ModernName.Text = LocalProfile.Current?["Name"] as string ?? "Desktop Mode";
            ModernPhoto.Fill = LocalProfile.Photo();
            ModernPerson.Visibility = ModernPhoto.Fill == null ? Visibility.Visible : Visibility.Collapsed;
        }

        private void ApplySettingsSkin()
        {
            bool useModern = AppState.Instance.UseWindows11Skin;
            if (modern == useModern)
            {
                if (modern) RefreshModernProfile();
                return;
            }
            pageRefresh?.Stop();
            modern = useModern;
            var visible = modern ? Visibility.Visible : Visibility.Collapsed;
            ModernPane.Visibility = ModernTint.Visibility = ModernBackdrop.Visibility = ModernHeader.Visibility = SearchFrame.Visibility = visible;
            LegacyCaption.Visibility = LegacyPane.Visibility = DetailTitle.Visibility = modern ? Visibility.Collapsed : Visibility.Visible;
            SettingsBackButton.Width = modern ? 40 : 45;
            SettingsBackButton.Margin = modern ? new Thickness(4, 2, 4, 2) : new Thickness(0);
            if (modern)
            {
                SettingsBackButton.Height = 36;
                SettingsBackButton.Template = (ControlTemplate)Resources["ModernBackTemplate"];
            }
            else
            {
                SettingsBackButton.ClearValue(FrameworkElement.HeightProperty);
                SettingsBackButton.ClearValue(Control.TemplateProperty);
            }
            Windows.UI.Xaml.Automation.AutomationProperties.SetName(SettingsBackButton, "Back");
            CaptionRow.Height = new GridLength(modern ? 48 : 36);
            TitleText.FontWeight = modern ? Windows.UI.Text.FontWeights.Normal : Windows.UI.Text.FontWeights.SemiBold;
            if (modern)
            {
                RefreshModernProfile();
                // Constrain the header and viewport together, before ScrollViewer measures its content.
                SettingsPageHost.MaxWidth = 1048;
                SettingsScroll.HorizontalContentAlignment = HorizontalAlignment.Stretch;
                SettingsScroll.HorizontalScrollMode = ScrollMode.Disabled;
                SettingsScroll.HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled;
                PageColumn.Margin = new Thickness(24, 0, 24, 24);
                ResizeModernSettings();
                if (DetailPage.Visibility == Visibility.Visible)
                    ShowModernDetail((string)SectionTitle.Tag, (string)DetailTitle.Tag);
                else ShowModernSection("Home");
            }
            else
            {
                CompactSearchFlyout.Hide();
                pairedDevices = null;
                ModernDevice.Visibility = ModernMenu.Visibility = ModernLanding.Visibility = ModernSearchButton.Visibility = Visibility.Collapsed;
                TitleText.Margin = new Thickness(52, 0, 150, 0);
                SettingsSplitView.DisplayMode = SplitViewDisplayMode.Inline;
                SettingsSplitView.OpenPaneLength = 300;
                SettingsSplitView.IsPaneOpen = true;
                SettingsBackButton.IsEnabled = true;
                SettingsPageHost.ClearValue(FrameworkElement.MaxWidthProperty);
                SettingsScroll.ClearValue(Control.HorizontalContentAlignmentProperty);
                SettingsScroll.ClearValue(ScrollViewer.HorizontalScrollModeProperty);
                SettingsScroll.ClearValue(ScrollViewer.HorizontalScrollBarVisibilityProperty);
                PageColumn.Margin = new Thickness(0);
                DetailContent.Margin = new Thickness(40, 34, 32, 40);
                DetailCard.Visibility = Visibility.Visible;
                DetailCard.Style = null;
                SettingsScroll.ClearValue(Control.BackgroundProperty);
                SettingsSplitView.ClearValue(SplitView.PaneBackgroundProperty);
                if (modernPage == null) ShowHome();
            }
        }

        private void RefreshModernColors()
        {
            SettingsScroll.Background = new SolidColorBrush(Colors.Transparent);
            SettingsSplitView.PaneBackground = ActualWidth < 1008 ? ModernBackdrop.Background : new SolidColorBrush(Colors.Transparent);
        }

        private void ResizeModernSettings()
        {
            if (!modern) return;
            bool narrow = ActualWidth < 1008;
            SettingsSplitView.DisplayMode = narrow ? SplitViewDisplayMode.Overlay : SplitViewDisplayMode.Inline;
            SettingsSplitView.IsPaneOpen = !narrow;
            RefreshModernColors();
            SettingsSplitView.OpenPaneLength = 300;
            ModernMenu.Visibility = narrow ? Visibility.Visible : Visibility.Collapsed;
            SetSearchExpanded(!narrow);
            TitleText.Margin = new Thickness(narrow ? 94 : 52, 0, 150, 0);
            ModernSearch.Width = Math.Max(150, Math.Min(516, ActualWidth - 420));
            DetailContent.Margin = new Thickness(20, 0, 20, 22);
        }

        private void SetSearchExpanded(bool expanded)
        {
            if (expanded && CompactSearchFlyout.IsOpen) CompactSearchFlyout.Hide();
            SearchFrame.Visibility = expanded ? Visibility.Visible : Visibility.Collapsed;
            ModernSearchButton.Visibility = expanded ? Visibility.Collapsed : Visibility.Visible;
        }

        private void CompactSearch_Opened(object sender, object e)
        {
            CompactSearch.Width = Math.Max(160, Math.Min(516, ActualWidth - 48));
            CompactSearch.Text = "";
            CompactSearch.Focus(FocusState.Keyboard);
        }

        private void ModernDevice_SizeChanged(object sender, SizeChangedEventArgs e)
        {
            double width = e.NewSize.Width;
            DeviceActions.Orientation = width >= 780 ? Orientation.Horizontal : Orientation.Vertical;
            DeviceActions.Visibility = width >= 425 ? Visibility.Visible : Visibility.Collapsed;
            DevicePreview.Visibility = width >= 540 || width < 425 ? Visibility.Visible : Visibility.Collapsed;
        }

        private void RefreshConnectionSummary()
        {
            ConnectionName.Text = ShellText.Get("Network");
            ConnectionState.Text = ShellText.Get("Not connected");
            ConnectionGlyph.Glyph = "\uE701";
            try
            {
                var profile = NetworkInformation.GetInternetConnectionProfile();
                if (profile == null) return;
                ConnectionName.Text = profile.ProfileName;
                ConnectionGlyph.Glyph = profile.IsWlanConnectionProfile ? "\uE701" : "\uE839";
                ConnectionState.Text = profile.GetNetworkConnectivityLevel() == NetworkConnectivityLevel.InternetAccess
                    ? ShellText.Get("Connected") : ShellText.Get("No internet access");
            }
            catch (Exception) { ConnectionState.Text = ShellText.Get("Status unavailable"); }
        }

        private void ModernMenu_Click(object sender, RoutedEventArgs e) =>
            SettingsSplitView.IsPaneOpen = !SettingsSplitView.IsPaneOpen;

        private void ModernParent_Click(object sender, RoutedEventArgs e) => ShowModernSection(modernSection);

        private static string ModernLabel(string name)
        {
            switch (name)
            {
                case "Update & Security": return ShellText.Get("Windows Update");
                case "Network & Internet": return ShellText.Get("Network & Internet");
                case "Power & sleep": return ShellText.Get("Power & battery");
                default: return ShellText.Get(name);
            }
        }

        private void ModernNavigate_Click(object sender, RoutedEventArgs e)
        {
            string target = (string)((FrameworkElement)sender).Tag;
            if (target == "Bluetooth & devices") OpenBluetoothSettings();
            else if (target == "Installed apps") NavigateToSetting("Apps");
            else if (target == "Home" || sections.ContainsKey(target)) ShowModernSection(target);
            else NavigateToSetting(target);
        }

        private void NavigateToSetting(string page)
        {
            foreach (var section in sections)
            {
                var item = section.Value.Items.OfType<ListViewItem>().FirstOrDefault(x => (string)x.Tag == page);
                if (item == null || !item.IsEnabled) continue;
                if (page == "Users") Accounts_Click(this, null);
                else if (page == "Apps") Apps_Click(this, null);
                else OpenDetail(section.Key, page);
                return;
            }
        }

        private void SetModernHeader(string section, string page)
        {
            bool navigating = section != modernSection || page != modernPage;
            modernSection = section;
            modernPage = page;
            bool detail = page != null;
            if (detail) pairedDevices = null;
            HomePage.Visibility = Visibility.Collapsed;
            DetailPage.Visibility = SettingsBackButton.Visibility = Visibility.Visible;
            SettingsBackButton.IsEnabled = section != "Home";
            bool showParent = detail && ModernLabel(page) != ModernLabel(section);
            ModernParent.Visibility = ModernChevron.Visibility = showParent ? Visibility.Visible : Visibility.Collapsed;
            ModernParent.Content = ModernLabel(section);
            ModernHeading.Text = page == "Apps" ? ShellText.Get("Installed apps") : ModernLabel(page ?? section);
            if (!detail && (section == "Home" || section == "System")) RefreshConnectionSummary();
            ModernDevice.Visibility = !detail && (section == "Home" || section == "System") ? Visibility.Visible : Visibility.Collapsed;
            ModernLanding.Visibility = detail ? Visibility.Collapsed : Visibility.Visible;
            DetailCard.Visibility = detail ? Visibility.Visible : Visibility.Collapsed;
            DetailCard.Style = (Style)Resources["ModernCardPanel"];
            if (SettingsSplitView.DisplayMode == SplitViewDisplayMode.Overlay) SettingsSplitView.IsPaneOpen = false;
            SettingsScroll.ChangeView(0, 0, null, true);
            if (ModernSearch.FocusState != FocusState.Unfocused) SettingsScroll.Focus(FocusState.Programmatic);
            ModernSearch.Text = "";
            ModernSearch.IsSuggestionListOpen = false;
            SetSearchExpanded(ActualWidth >= 1008);
            foreach (Button button in ModernCategories.Children)
            {
                bool selected = (string)button.Tag == section;
                button.Background = new SolidColorBrush(selected ? Color.FromArgb(25, 128, 128, 128) : Colors.Transparent);
                ((Grid)button.Content).Children[0].Visibility = selected ? Visibility.Visible : Visibility.Collapsed;
            }

            if (navigating) PlayPageRefresh();
        }

        private void PlayPageRefresh()
        {
            // Settings reuses its controls instead of navigating a Frame.
            pageRefresh?.Stop();
            if (!modern || !IsLoaded || Visibility != Visibility.Visible ||
                !new Windows.UI.ViewManagement.UISettings().AnimationsEnabled) return;

            if (pageRefresh == null)
            {
                pageRefresh = (Storyboard)Resources["ModernPageRefresh"];
                Storyboard.SetTarget(pageRefresh.Children[0], PageEntranceOffset);
                Storyboard.SetTarget(pageRefresh.Children[1], PageColumn);
            }
            pageRefresh.Begin();
        }

        private void ShowModernDetail(string section, string page)
        {
            EnsureCategories();
            SetModernHeader(section, page);
        }

        private void EnsureCategories()
        {
            if (ModernCategories.Children.Count > 0) return;
            AddCategory("Home", "Home");
            AddCategory("System", "System");
            AddCategory("Bluetooth & devices", "Bluetooth");
            AddCategory("Network & Internet", "Network");
            AddCategory("Personalization", "Personalize");
            AddCategory("Apps", "Apps");
            AddCategory("Accounts", "Accounts");
            AddCategory("Time & Language", "TimeLanguage");
            AddCategory("Gaming", "Gaming");
            AddCategory("Accessibility", "Accessibility");
            AddCategory("Privacy & security", "Security");
            AddCategory("Update & Security", "WindowsUpdate");
        }

        private static FontIcon Glyph(string glyph, double size = 18) => new FontIcon
        {
            FontFamily = new FontFamily("Segoe Fluent Icons, Segoe MDL2 Assets"),
            Glyph = glyph, FontSize = size, VerticalAlignment = VerticalAlignment.Center
        };

        private void AddCategory(string section, string iconName)
        {
            var grid = new Grid();
            grid.Children.Add(new Border { Width = 3, Height = 16, CornerRadius = new CornerRadius(2),
                Background = new SolidColorBrush(new Windows.UI.ViewManagement.UISettings().GetColorValue(Windows.UI.ViewManagement.UIColorType.Accent)),
                HorizontalAlignment = HorizontalAlignment.Left });
            var line = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 14, Margin = new Thickness(10, 0, 0, 0) };
            line.Children.Add(new BitmapIcon
            {
                Width = 20, Height = 20,
                ShowAsMonochrome = false,
                UriSource = new Uri("ms-appx:///Assets/Windows11/Settings/" + iconName + ".png")
            });
            line.Children.Add(new TextBlock { Text = ModernLabel(section), VerticalAlignment = VerticalAlignment.Center });
            grid.Children.Add(line);
            var button = new Button { Style = (Style)Resources["ModernRow"], Content = grid, Tag = section,
                Padding = new Thickness(0), MinHeight = 36, Height = 36, CornerRadius = new CornerRadius(4),
                IsEnabled = section == "Home" || section == "Bluetooth & devices" || sections.ContainsKey(section) };
            button.Click += ModernNavigate_Click;
            ModernCategories.Children.Add(button);
        }

        private Button SettingRow(ListViewItem item, bool compact)
        {
            string page = (string)item.Tag;
            var original = (StackPanel)item.Content;
            var grid = new Grid { ColumnSpacing = 20 };
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            grid.ColumnDefinitions.Add(new ColumnDefinition());
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            grid.Children.Add(Glyph(((FontIcon)original.Children[0]).Glyph, 20));
            var text = new StackPanel { VerticalAlignment = VerticalAlignment.Center };
            string title = page == "Apps" ? ShellText.Get("Installed apps") : ModernLabel(page);
            text.Children.Add(new TextBlock { Text = title });
            if (!compact && descriptions.TryGetValue(page, out string description))
                text.Children.Add(new TextBlock { Text = ShellText.Get(description), FontSize = 12, Opacity = .72,
                    TextWrapping = TextWrapping.Wrap });
            Grid.SetColumn(text, 1);
            grid.Children.Add(text);
            var chevron = Glyph("\uE76C", 12);
            Grid.SetColumn(chevron, 2);
            grid.Children.Add(chevron);
            var row = new Button { Style = (Style)Resources["ModernRow"], Content = grid,
                Tag = page == "Apps" ? "Installed apps" : page };
            if (compact)
            {
                row.Padding = new Thickness(24, 14, 24, 14);
                row.Background = new SolidColorBrush(Colors.Transparent);
                row.CornerRadius = new CornerRadius(0);
                row.BorderThickness = new Thickness(0, 1, 0, 0);
                row.BorderBrush = new SolidColorBrush(Color.FromArgb(25, 0, 0, 0));
            }
            row.SetBinding(IsEnabledProperty, new Binding { Source = item, Path = new PropertyPath("IsEnabled"), Mode = BindingMode.OneWay });
            row.Click += ModernNavigate_Click;
            return row;
        }

        private void ShowModernSection(string section)
        {
            EnsureCategories();
            ClearPasswords();
            SetModernHeader(section, null);
            pairedDevices = null;
            ModernLanding.Children.Clear();
            if (section == "Home")
            {
                BuildModernHome();
                return;
            }
            foreach (ListViewItem item in sections[section].Items)
                ModernLanding.Children.Add(SettingRow(item, false));
        }

        private StackPanel HomeCard(Panel parent, string heading)
        {
            var content = new StackPanel();
            content.Children.Add(new TextBlock { Text = ShellText.Get(heading), Margin = new Thickness(24, 24, 16, 20),
                FontSize = 20, FontWeight = Windows.UI.Text.FontWeights.SemiBold, TextWrapping = TextWrapping.Wrap });
            parent.Children.Add(new Border { Child = content, Style = (Style)Resources["ModernCardPanel"] });
            return content;
        }

        private void BuildModernHome()
        {
            var grid = new Grid { ColumnSpacing = 8, RowSpacing = 8 };
            grid.ColumnDefinitions.Add(new ColumnDefinition());
            grid.ColumnDefinitions.Add(new ColumnDefinition());
            grid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            grid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            var left = new StackPanel { Spacing = 8 };
            var right = new StackPanel { Spacing = 8 };
            grid.Children.Add(left);
            grid.Children.Add(right);
            grid.SizeChanged += (s, e) =>
            {
                bool wide = e.NewSize.Width >= 670;
                Grid.SetColumn(right, wide ? 1 : 0);
                Grid.SetRow(right, wide ? 0 : 1);
                Grid.SetColumnSpan(left, wide ? 1 : 2);
                Grid.SetColumnSpan(right, wide ? 1 : 2);
            };
            ModernLanding.Children.Add(grid);
            var recommended = HomeCard(left, "Recommended settings");
            recommended.Children.Add(new TextBlock { Text = "Recent and commonly used settings", Opacity = .8, FontSize = 14,
                Margin = new Thickness(24, -8, 16, 24) });
            foreach (var item in new[] { DisplayNav, SoundNav, (ListViewItem)AppsNavigation.Items[0] })
                recommended.Children.Add(SettingRow(item, true));

            var personalize = HomeCard(left, "Personalize your device");
            var wallpapers = new Grid { ColumnSpacing = 4, RowSpacing = 4, MaxWidth = 356, HorizontalAlignment = HorizontalAlignment.Left, Margin = new Thickness(22, 0, 22, 18) };
            for (int i = 0; i < 3; ++i) wallpapers.ColumnDefinitions.Add(new ColumnDefinition());
            personalize.SizeChanged += (sender, args) => wallpapers.Width = Math.Max(0, Math.Min(356, args.NewSize.Width - 44));
            for (int i = 0; i < 2; ++i) wallpapers.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            string[] paths = { "Assets/Windows11/wallpaper_dark.jpg", "Assets/Windows11/wallpaper_white.jpg",
                "Windows10x-js-main/Walls/wall1.jpg", "Windows10x-js-main/Walls/wall2.jpg",
                "Windows10x-js-main/Walls/wall3.jpg", "Windows10x-js-main/Walls/wall4.jpg" };
            for (int i = 0; i < paths.Length; ++i)
            {
                string uri = "ms-appx:///" + paths[i];
                var thumbnail = new BitmapImage { DecodePixelWidth = 240, UriSource = new Uri(uri) };
                // Keep the image visible while the solid frame changes state.
                var button = new Button
                {
                    Style = (Style)Resources["ModernRow"], Tag = uri, Height = 94,
                    VerticalContentAlignment = VerticalAlignment.Stretch,
                    Padding = new Thickness(2), CornerRadius = new CornerRadius(6),
                    Background = new SolidColorBrush(Colors.Transparent),
                    Content = new Border
                    {
                        CornerRadius = new CornerRadius(4),
                        Background = new ImageBrush { ImageSource = thumbnail, Stretch = Stretch.UniformToFill }
                    }
                };
                Windows.UI.Xaml.Automation.AutomationProperties.SetName(button, "Set wallpaper " + (i + 1));
                button.Click += (sender, args) =>
                {
                    Wallpaper_Click(sender, args);
                    HighlightWallpaper(wallpapers);
                };
                Grid.SetColumn(button, i % 3);
                Grid.SetRow(button, i / 3);
                wallpapers.Children.Add(button);
            }
            HighlightWallpaper(wallpapers);
            personalize.Children.Add(wallpapers);
            personalize.Children.Add(SettingRow((ListViewItem)PersonalizationNavigation.Items[2], true));
            var bluetooth = HomeCard(right, "Bluetooth devices");
            bluetooth.Children.Add(new TextBlock { Text = "Manage, add and remove devices", Opacity = .8,
                TextWrapping = TextWrapping.Wrap, Margin = new Thickness(24, -8, 16, 24) });
            pairedDevices = new StackPanel();
            bluetooth.Children.Add(pairedDevices);
            var manage = new Button { Style = (Style)Resources["ModernRow"], Background = new SolidColorBrush(Colors.Transparent),
                Tag = "Bluetooth & devices", Content = ShellText.Get("Show all devices"), Padding = new Thickness(24, 12, 24, 12) };
            manage.Click += ModernNavigate_Click;
            bluetooth.Children.Add(manage);
            RefreshPairedDevices();
            var device = HomeCard(right, "Device settings");
            foreach (var item in new[] { NetworkStatusNav, PowerNav, (ListViewItem)PersonalizationNavigation.Items[5] })
                device.Children.Add(SettingRow(item, true));
            var account = HomeCard(right, "Your account");
            account.Children.Add(SettingRow((ListViewItem)AccountsNavigation.Items[0], true));
        }

        private void HighlightWallpaper(Grid wallpapers)
        {
            var current = Windows.Storage.ApplicationData.Current.LocalSettings.Values["backgroundImagePath"] as string;
            if (string.IsNullOrWhiteSpace(current)) current = AppState.Instance.DefaultWallpaper(ActualTheme);
            var accent = new Windows.UI.ViewManagement.UISettings().GetColorValue(Windows.UI.ViewManagement.UIColorType.Accent);
            foreach (Button button in wallpapers.Children)
            {
                bool selected = string.Equals(current, (string)button.Tag, StringComparison.OrdinalIgnoreCase);
                button.BorderThickness = new Thickness(2);
                button.BorderBrush = new SolidColorBrush(selected ? accent : Colors.Transparent);
                Windows.UI.Xaml.Automation.AutomationProperties.SetItemStatus(button, selected ? "Selected" : "");
            }
        }

        private StackPanel pairedDevices;
        private int pairedRequest;

        private async void OpenBluetoothSettings()
        {
            var panel = pairedDevices;
            try
            {
                if (await Windows.System.Launcher.LaunchUriAsync(new Uri("ms-settings:bluetooth"))) return;
            }
            catch (Exception) { }
            if (panel == pairedDevices && panel != null && modern && modernSection == "Home")
                ShowBluetoothStatus(panel, "Bluetooth settings are unavailable on this device.");
        }

        private static void ShowBluetoothStatus(StackPanel panel, string message)
        {
            panel.Children.Clear();
            panel.Children.Add(new TextBlock { Text = ShellText.Get(message), Opacity = .72, TextWrapping = TextWrapping.Wrap,
                Margin = new Thickness(24, 12, 24, 12) });
        }

        private async void RefreshPairedDevices()
        {
            var panel = pairedDevices;
            if (panel == null || !modern || modernSection != "Home" || Visibility != Visibility.Visible) return;
            int request = ++pairedRequest;
            ShowBluetoothStatus(panel, "Looking for paired devices...");
            try
            {
                var devices = await DeviceInformation.FindAllAsync(BluetoothDevice.GetDeviceSelectorFromPairingState(true));
                if (request != pairedRequest || panel != pairedDevices || !modern || modernSection != "Home") return;
                panel.Children.Clear();
                foreach (var device in devices.Where(d => !string.IsNullOrWhiteSpace(d.Name)).Take(3))
                {
                    var line = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 20, Margin = new Thickness(24, 0, 24, 0) };
                    line.Children.Add(Glyph("\uE702", 20));
                    var labels = new StackPanel { VerticalAlignment = VerticalAlignment.Center };
                    labels.Children.Add(new TextBlock { Text = device.Name, MaxWidth = 190, TextTrimming = TextTrimming.CharacterEllipsis });
                    labels.Children.Add(new TextBlock { Text = ShellText.Get("Paired"), FontSize = 12, Opacity = .75 });
                    line.Children.Add(labels);
                    panel.Children.Add(new Border { Child = line, Height = 68, BorderThickness = new Thickness(0, 1, 0, 0),
                        BorderBrush = new SolidColorBrush(Color.FromArgb(25, 0, 0, 0)) });
                }
                if (panel.Children.Count == 0) ShowBluetoothStatus(panel, "No paired devices found.");
            }
            catch (Exception)
            {
                if (request == pairedRequest && panel == pairedDevices)
                    ShowBluetoothStatus(panel, "Paired devices unavailable.");
            }
        }

        private sealed class SettingSuggestion
        {
            public string Page { get; set; }
            public string Title { get; set; }
            public override string ToString() => Title;
        }

        private IEnumerable<SettingSuggestion> SearchResults(string query)
        {
            if (string.IsNullOrWhiteSpace(query)) yield break;
            foreach (var section in sections)
            {
                foreach (ListViewItem item in section.Value.Items)
                {
                    if (!item.IsEnabled) continue;
                    string page = (string)item.Tag;
                    string title = page == "Apps" ? ShellText.Get("Installed apps") : ModernLabel(page);
                    descriptions.TryGetValue(page, out string description);
                    string keywords = string.Join(" ", ModernLabel(section.Key), title, ShellText.Get(description),
                        section.Key, page, description);
                    if (ShellText.ContainsText(keywords, query.Trim()))
                        yield return new SettingSuggestion { Page = page, Title = title };
                }
            }
        }

        private void ModernSearch_TextChanged(AutoSuggestBox sender, AutoSuggestBoxTextChangedEventArgs args)
        {
            if (args.Reason == AutoSuggestionBoxTextChangeReason.UserInput)
                sender.ItemsSource = SearchResults(sender.Text).ToList();
        }

        private void ModernSearch_QuerySubmitted(AutoSuggestBox sender, AutoSuggestBoxQuerySubmittedEventArgs args)
        {
            var choice = args.ChosenSuggestion as SettingSuggestion ?? SearchResults(args.QueryText).FirstOrDefault();
            if (choice == null) return;
            if (sender == CompactSearch) CompactSearchFlyout.Hide();
            NavigateToSetting(choice.Page);
        }
    }
}
