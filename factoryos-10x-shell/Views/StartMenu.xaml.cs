using Windows.UI.Xaml.Media.Animation;
using Windows.ApplicationModel.DataTransfer;
using factoryos_10x_shell.Library.Models.InternalData;
using factoryos_10x_shell.Library.Services.Helpers;
using factoryos_10x_shell;
using factoryos_10x_shell.Library.Services.Managers;
using factoryos_10x_shell.Library.ViewModels;
using factoryos_10x_shell.Services.Helpers;
using factoryos_10x_shell.Services.Files;
using factoryos_10x_shell.Services.Win32;
using factoryos_10x_shell.Library.Services.WebApps;
using Microsoft.Extensions.DependencyInjection;
using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Collections.Specialized;
using System.Globalization;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.WindowsRuntime;
using System.Runtime.Serialization.Json;
using System.Threading.Tasks;
using Windows.ApplicationModel;
using Windows.ApplicationModel.Core;
using Windows.Devices.Input;
using Windows.UI.ViewManagement;
using Windows.Foundation;
using Windows.Foundation.Collections;
using Windows.Graphics.Imaging;
using Windows.Globalization.Collation;
using Windows.Management.Deployment;
using Windows.Networking.Proximity;
using Windows.Storage;
using Windows.Storage.Streams;
using Windows.System;
using Windows.System.UserProfile;
using Windows.UI.Input.Preview.Injection;
using Windows.UI.Xaml;
using Windows.UI.Xaml.Controls;
using Windows.UI.Xaml.Controls.Primitives;
using Windows.UI.Xaml.Data;
using Windows.UI.Xaml.Input;
using Windows.UI.Xaml.Media;
using Windows.UI.Xaml.Media.Imaging;
using Windows.UI.Xaml.Navigation;
using static factoryos_10x_shell.Helpers.VisualHelper;
using static System.Net.Mime.MediaTypeNames;

namespace factoryos_10x_shell.Views
{
    public sealed partial class StartMenu : Page
    {

        private readonly IAppHelper appHelper;
        private readonly IWebAppService webAppService;
        private readonly IWindowManagerService windowManager;
        private readonly IStartManagerService startManager;
        private bool m_searching;
        private bool m_refreshQueued;
        private bool? m_windows11SearchStyle;
        private bool m_shortcutsLoading;
        private IReadOnlyList<StartIconModel> m_shortcuts = Array.Empty<StartIconModel>();
        private InputPane m_searchInputPane;
        private IReadOnlyList<StartIconModel> m_filteredApps = Array.Empty<StartIconModel>();
        private IReadOnlyList<WebAppDefinition> m_filteredWebApps = Array.Empty<WebAppDefinition>();
        private readonly Dictionary<string, BitmapImage> m_webAppIcons = new Dictionary<string, BitmapImage>(StringComparer.Ordinal);

        public StartMenu()
        {
            this.InitializeComponent();
            Loaded += (s, e) =>
            {
                LocalProfile.Changed += RefreshAccount;
                RefreshAccount();
                AppState.Instance.ShellSkinChanged += ApplyShellSkin;
                ApplyShellSkin();
            };
            Unloaded += (s, e) =>
            {
                ResetStartDrag();
                LocalProfile.Changed -= RefreshAccount;
                AppState.Instance.ShellSkinChanged -= ApplyShellSkin;
            };
            ActualThemeChanged += (s, e) => ApplyShellSkin();
            appHelper = App.ServiceProvider.GetRequiredService<IAppHelper>();
            webAppService = App.ServiceProvider.GetRequiredService<IWebAppService>();
            windowManager = App.ServiceProvider.GetRequiredService<IWindowManagerService>();
            startManager = App.ServiceProvider.GetRequiredService<IStartManagerService>();
            DataContext = App.ServiceProvider.GetRequiredService<StartMenuViewModel>();
            foreach (var app in ViewModel.StartIcons)
                app.IconName = ShellText.AppName(app.AppId, app.IconName);
            Loaded += (s, e) =>
            {
                UpdateSearchKeyboardPolicy();
                m_searchInputPane = InputPane.GetForCurrentView();
                m_searchInputPane.Showing += SearchInputPane_Showing;
                ViewModel.StartIcons.CollectionChanged += SearchSource_CollectionChanged;
                ViewModel.WebApps.CollectionChanged += SearchSource_CollectionChanged;
                webAppService.AppsChanged += WebAppCatalogChanged;
                RefreshSearchResults();
                _ = RefreshWin32ShortcutsAsync();
            };
            Unloaded += (s, e) =>
            {
                if (m_searchInputPane != null)
                    m_searchInputPane.Showing -= SearchInputPane_Showing;
                m_searchInputPane = null;
                ViewModel.StartIcons.CollectionChanged -= SearchSource_CollectionChanged;
                ViewModel.WebApps.CollectionChanged -= SearchSource_CollectionChanged;
                webAppService.AppsChanged -= WebAppCatalogChanged;
                m_webAppIcons.Clear();
            };
            RefreshSearchResults();
        }

        public ObservableCollection<StartIconModel> Windows11PinnedApps { get; } = new ObservableCollection<StartIconModel>();
        private readonly CollectionViewSource m_windows11GroupedApps = new CollectionViewSource { IsSourceGrouped = true };
        private IReadOnlyList<StartIconModel> m_windows11SearchResults = Array.Empty<StartIconModel>();
        public ObservableCollection<StartIconModel> Windows11RecentApps { get; } = new ObservableCollection<StartIconModel>();
        private const string RecentKey = "Windows11.StartRecent";
        private static readonly List<StartIconModel> RecentEntries = LoadRecent();
        private static List<StartIconModel> LoadRecent()
        {
            var entries = new List<StartIconModel>();
            try
            {
                if (ApplicationData.Current.LocalSettings.Values[RecentKey] is ApplicationDataCompositeValue saved)
                {
                    for (int i = 0; i < 12; i++)
                    {
                        if (saved.TryGetValue("app" + i, out var id) && id is string appId)
                            entries.Add(new StartIconModel { AppId = appId });
                        else if (saved.TryGetValue("file" + i, out var value) && value is string token &&
                            saved.TryGetValue("name" + i, out var name) &&
                            Windows.Storage.AccessCache.StorageApplicationPermissions.MostRecentlyUsedList.ContainsItem(token))
                            entries.Add(new StartIconModel { Data = token, IconName = name as string, IconGlyph = "\uE8A5" });
                    }
                }
            }
            catch (Exception ex) { Debug.WriteLine($"Start recent load: {ex.HResult:X8}"); }
            return entries;
        }

        private static void SaveRecent()
        {
            if (RecentEntries.Count > 12) RecentEntries.RemoveRange(12, RecentEntries.Count - 12);
            try
            {
                var saved = new ApplicationDataCompositeValue();
                for (int i = 0; i < RecentEntries.Count; i++)
                {
                    var entry = RecentEntries[i];
                    if (entry.Data is string token)
                    {
                        saved["file" + i] = token;
                        saved["name" + i] = entry.IconName;
                    }
                    else if (entry.AppId != null) saved["app" + i] = entry.AppId;
                }
                ApplicationData.Current.LocalSettings.Values[RecentKey] = saved;
            }
            catch (Exception ex) { Debug.WriteLine($"Start recent save: {ex.HResult:X8}"); }
        }
        internal Func<StorageFile, StorageFolder, Task> OpenRecentFile { get; set; }

        internal static void RememberFile(StorageFile file)
        {
            if (!AppState.Instance.UseWindows11Skin || file == null || string.IsNullOrEmpty(file.Path)) return;
            object reference = file;
            try { reference = Windows.Storage.AccessCache.StorageApplicationPermissions.MostRecentlyUsedList.Add(file); }
            catch (Exception ex) { Debug.WriteLine($"Start recent access: {ex.HResult:X8}"); }
            RecentEntries.RemoveAll(entry => Equals(entry.Data, reference) || (entry.Data is StorageFile old &&
                string.Equals(old.Path, file.Path, StringComparison.OrdinalIgnoreCase)));
            RecentEntries.Insert(0, new StartIconModel
            {
                IconName = file.Name, Data = reference, IconGlyph = "\uE8A5"
            });
            SaveRecent();
        }
        private bool m_pinsExpanded = true;
        private bool m_recentExpanded;
        private int m_pinColumns = 6;
        private string m_startView = ApplicationData.Current.LocalSettings.Values["Windows11.StartView"] as string ?? "List";
        private bool m_windows11ShowAlphabet;
        private IReadOnlyList<Windows11AppGroup> m_windows11AppGroups = Array.Empty<Windows11AppGroup>();
        private readonly List<StartIconModel> m_windows11Pins = new List<StartIconModel>();
        private const string Windows11PinsSetting = "Windows11.StartPins";
        private const string StoreStartPinSeededKey = "CoreShellDefaults_StoreStartPin_v1";

        private List<string> GetWindows11PinIds()
        {
            var values = ApplicationData.Current.LocalSettings.Values;
            if (!(values[Windows11PinsSetting] is string saved))
                return new List<string> { "CoreShell.Files", "CoreShell.Firefox", "CoreShell.Notepad",
                    "CoreShell.Calculator", "CoreShell.Settings", "CoreShell.Store" };

            var pins = saved.Split(new[] { '\n' }, StringSplitOptions.RemoveEmptyEntries).ToList();
            if (!(values[StoreStartPinSeededKey] is bool seeded && seeded))
            {
                if (!pins.Contains("CoreShell.Store", StringComparer.OrdinalIgnoreCase))
                {
                    pins.Add("CoreShell.Store");
                    values[Windows11PinsSetting] = string.Join("\n", pins);
                }
                values[StoreStartPinSeededKey] = true;
            }
            return pins;
        }

        private void UpdateWindows11Start()
        {
            if (!AppState.Instance.UseWindows11Skin) return;

            var apps = m_filteredApps.Select(app => app.AppId == "CoreShell.Files" ? new StartIconModel
            {
                AppId = app.AppId,
                IconName = app.IconName,
                IconSource = (ImageSource)Windows.UI.Xaml.Application.Current.Resources["Windows11FilesIcon"],
                IconGlyph = string.Empty
            } : app).Concat(m_filteredWebApps.Select(app => new StartIconModel
            {
                AppId = "web:" + app.Id,
                IconName = app.Name,
                IconSource = GetWebAppIcon(app.IconUri),
                IconGlyph = string.IsNullOrEmpty(app.IconUri) ? "\uE774" : string.Empty,
                Data = app
            })).OrderBy(app => app.IconName, StringComparer.Create(ShellText.FormattingCulture, true)).ToList();

            bool tiles = !m_searching && (m_startView == "Grid" || m_startView == "Category");
            bool category = tiles && m_startView == "Category";
            if (m_searching || category) m_windows11ShowAlphabet = false;
            StartHomeHeader.Visibility = m_searching ? Visibility.Collapsed : Visibility.Visible;
            Windows11NoResults.Visibility = m_searching && apps.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
            AlphabetBack.Visibility = Windows11AlphabetView.Visibility = m_windows11ShowAlphabet ? Visibility.Visible : Visibility.Collapsed;
            Windows11AllApps.Visibility = m_windows11ShowAlphabet ? Visibility.Collapsed : Visibility.Visible;
            StartViewLabel.Text = ShellText.Get("View") + ": " + ShellText.Get(m_startView);
            var panel = (ItemsPanelTemplate)Resources[category ? "CategoryItemsPanelTemplate" : tiles ? "GridItemsPanelTemplate" : "ListItemsPanelTemplate"];
            if (Windows11AllApps.ItemsPanel != panel) Windows11AllApps.ItemsPanel = panel;
            Windows11AllApps.ItemTemplate = (DataTemplate)Resources[category ? "AllAppsCategoryViewItemDataTemplateGrid_2511" : tiles ? "PinnedListItemDataTemplate" : "StartListEntry"];
            if (m_searching)
            {
                m_windows11SearchResults = apps;
                Windows11AllApps.ItemsSource = apps;
                return;
            }

            var collation = new CharacterGroupings(ShellText.LanguageTag);
            m_windows11AppGroups = apps
                .GroupBy(app => category ? StartCategory(app) : GetWindows11AppGroupKey(app.IconName, collation), StringComparer.OrdinalIgnoreCase)
                .OrderBy(group => group.Key == "&" ? 0 : group.Key == "#" ? 1 : group.Key == Windows11AppGroup.OtherScripts ? 3 : 2)
                .ThenBy(group => group.Key, StringComparer.Create(ShellText.FormattingCulture, true))
                .Select(group => new Windows11AppGroup(group.Key, group, tiles)).ToList();
            if (category)
                Windows11AllApps.ItemsSource = m_windows11AppGroups.Select(group => new StartCategoryCard(group)).ToList();
            else
            {
                m_windows11GroupedApps.Source = m_windows11AppGroups;
                Windows11AllApps.ItemsSource = m_windows11GroupedApps.View;
            }
            if (m_windows11ShowAlphabet) UpdateWindows11Alphabet();

            m_windows11Pins.Clear();
            foreach (var id in GetWindows11PinIds())
            {
                var app = apps.FirstOrDefault(item => item.AppId == id);
                if (app != null) m_windows11Pins.Add(app);
            }
            RefreshPinnedRows();
            m_recentApps = RecentEntries.Select(entry => entry.Data != null ? entry : apps.FirstOrDefault(item => item.AppId == entry.AppId))
                .Where(app => app != null).ToList();
            RefreshRecentRows();
        }

        private Flyout m_categoryFlyout;

        private void Category_Click(object sender, RoutedEventArgs e)
        {
            if (!(sender is Button button) || !(button.DataContext is StartCategoryCard card)) return;
            var grid = new GridView
            {
                ItemsSource = card.Apps, SelectionMode = ListViewSelectionMode.None,
                ItemTemplate = (DataTemplate)Resources["PinnedListItemDataTemplate"],
                ItemContainerStyle = (Style)Resources["StartTileContainer"],
                ItemsPanel = (ItemsPanelTemplate)Resources["GridItemsPanelTemplate"],
                Width = Math.Min(420, Math.Max(140, ActualWidth - 100)),
                MaxHeight = Math.Max(100, ActualHeight - 200)
            };
            var flyout = new Flyout { Content = grid };
            m_categoryFlyout = flyout;
            flyout.Closed += (source, args) =>
            {
                if (m_categoryFlyout == flyout) m_categoryFlyout = null;
            };
            flyout.ShowAt(button);
        }

        private static string StartCategory(StartIconModel app)
        {
            if (app.Data is WebAppDefinition) return ShellText.Get("Web apps");
            switch (app.AppId)
            {
                case "CoreShell.Firefox":
                case "CoreShell.Store": return "Internet & shopping";
                case "CoreShell.Notepad":
                case "CoreShell.Calculator": return "Productivity";
            }
            return app.AppId?.StartsWith("CoreShell.", StringComparison.Ordinal) == true ? "System tools" : "Other apps";
        }

        private BitmapImage GetWebAppIcon(string iconUri)
        {
            if (string.IsNullOrEmpty(iconUri)) return null;
            if (!m_webAppIcons.TryGetValue(iconUri, out var image) &&
                Uri.TryCreate(iconUri, UriKind.Absolute, out var uri))
            {
                image = new BitmapImage { DecodePixelWidth = 64, UriSource = uri };
                m_webAppIcons.Add(iconUri, image);
            }
            return image;
        }

        private static string GetWindows11AppGroupKey(string name, CharacterGroupings collation)
        {
            if (string.IsNullOrWhiteSpace(name)) return "&";
            name = name.TrimStart();
            if (char.IsDigit(name, 0)) return "#";
            if (!char.IsLetter(name, 0)) return "&";

            string label = collation.Lookup(name);
            return !string.IsNullOrEmpty(label) && char.IsLetter(label, 0) ? label : Windows11AppGroup.OtherScripts;
        }


        private IReadOnlyList<StartIconModel> m_recentApps = Array.Empty<StartIconModel>();

        private StartIconModel m_dragApp;
        private ScrollViewer m_dragScroll;
        private readonly DispatcherTimer m_edgeTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(33) };
        private Grid m_scrollEdge;

        private void StartDrag(object sender, DragItemsStartingEventArgs e)
        {
            m_dragApp = e.Items.OfType<StartIconModel>().FirstOrDefault();
            if (m_searching || m_windows11Pins.Count == 0 || string.IsNullOrEmpty(m_dragApp?.AppId))
            {
                e.Cancel = true;
                m_dragApp = null;
                return;
            }
            e.Data.RequestedOperation = DataPackageOperation.Copy;
            e.Data.Properties.Title = m_dragApp.IconName;
            DependencyObject node = Windows11AllApps.ItemsPanelRoot;
            while (node != null && node != Windows11AllApps && !(node is ScrollViewer))
                node = VisualTreeHelper.GetParent(node);
            m_dragScroll = node as ScrollViewer;
            if (m_dragScroll == null) return;
            ScrollUpHitTarget.Visibility = ScrollDownHitTarget.Visibility = Visibility.Visible;
            m_edgeTimer.Tick += EdgeTick;
        }

        private void EdgeTick(object sender, object e)
        {
            if (m_dragScroll == null || m_scrollEdge == null) return;
            var target = m_dragScroll.VerticalOffset + (m_scrollEdge == ScrollUpHitTarget ? -12 : 12);
            m_dragScroll.ChangeView(null, Math.Max(0, Math.Min(target, m_dragScroll.ScrollableHeight)), null, true);
        }

        private void AnimateEdge(Grid edge, bool entered)
        {
            bool up = edge == ScrollUpHitTarget;
            var glyph = up ? ScrollUpGlyph : ScrollDownGlyph;
            var animation = new DoubleAnimationUsingKeyFrames();
            animation.KeyFrames.Add(new SplineDoubleKeyFrame
            {
                KeyTime = KeyTime.FromTimeSpan(TimeSpan.FromMilliseconds(entered ? 333 : 167)),
                KeySpline = new KeySpline { ControlPoint1 = new Point(0, 0), ControlPoint2 = new Point(0, 1) },
                Value = entered ? (up ? -8 : 8) : 0
            });
            Storyboard.SetTarget(animation, glyph.RenderTransform);
            Storyboard.SetTargetProperty(animation, "TranslateY");
            var storyboard = new Storyboard();
            var hover = new DoubleAnimation
            {
                To = entered ? 1 : 0,
                Duration = new Duration(TimeSpan.FromMilliseconds(83))
            };
            Storyboard.SetTarget(hover, up ? ScrollUpHot : ScrollDownHot);
            Storyboard.SetTargetProperty(hover, "Opacity");
            storyboard.Children.Add(hover);
            storyboard.Children.Add(animation);
            storyboard.Begin();
        }

        private void EdgeEnter(object sender, DragEventArgs e)
        {
            if (m_dragScroll == null) return;
            m_scrollEdge = (Grid)sender;
            AnimateEdge(m_scrollEdge, true);
            m_edgeTimer.Start();
        }

        private void EdgeLeave(object sender, DragEventArgs e)
        {
            if (sender != m_scrollEdge) return;
            StopEdge();
        }

        private void StopEdge()
        {
            m_edgeTimer.Stop();
            if (m_scrollEdge != null) AnimateEdge(m_scrollEdge, false);
            m_scrollEdge = null;
        }

        private void EndDrag(ListViewBase sender, DragItemsCompletedEventArgs e) => ResetStartDrag();

        internal void ResetStartDrag()
        {
            StopEdge();
            m_edgeTimer.Tick -= EdgeTick;
            m_dragScroll = null;
            m_dragApp = null;
            ScrollUpHitTarget.Visibility = ScrollDownHitTarget.Visibility = Visibility.Collapsed;
        }

        private void PinsDragOver(object sender, DragEventArgs e)
        {
            if (m_dragApp != null) e.AcceptedOperation = DataPackageOperation.Copy;
        }

        private void PinsDrop(object sender, DragEventArgs e)
        {
            if (m_dragApp == null) return;
            var ids = GetWindows11PinIds();
            if (ids.Contains(m_dragApp.AppId)) return;
            ids.Add(m_dragApp.AppId);
            ApplicationData.Current.LocalSettings.Values[Windows11PinsSetting] = string.Join("\n", ids);
            m_pinsExpanded = true;
            e.Handled = true;
            UpdateWindows11Start();
        }

        private void StartList_SizeChanged(object sender, SizeChangedEventArgs e)
        {
            if (e.NewSize.Width <= 0 || !AppState.Instance.UseWindows11Skin) return;
            var width = e.NewSize.Width;
            m_pinColumns = Math.Max(1, Math.Min(8, (int)((width - 32) / 96)));
            Windows11Pins.Width = 96 * m_pinColumns;
            Windows11Pins.HorizontalAlignment = HorizontalAlignment.Left;
            RefreshPinnedRows();
            SizeRecentGrid();
        }

        private void SizeRecentGrid()
        {
            if (!(RecentGrid.ItemsPanelRoot is ItemsWrapGrid grid)) return;
            double width = Math.Max(1, Windows11AllApps.ActualWidth - 66);
            int columns = width < 380 ? 1 : 2;
            grid.MaximumRowsOrColumns = columns;
            // Compact layout: a 268 DIP target and 20 DIP gutter per column.
            grid.ItemWidth = Math.Floor(width / columns);
            RecentGrid.Height = Math.Ceiling(Windows11RecentApps.Count / (double)columns) * 56;
        }

        private void RecentPanel_Loaded(object sender, RoutedEventArgs e) => SizeRecentGrid();

        private static void SyncRows(ObservableCollection<StartIconModel> rows, IReadOnlyList<StartIconModel> source, int count)
        {
            while (rows.Count > count) rows.RemoveAt(rows.Count - 1);
            for (int i = 0; i < count; i++)
            {
                if (i == rows.Count) rows.Add(source[i]);
                else if (rows[i] != source[i]) rows[i] = source[i];
            }
        }

        private void RefreshPinnedRows()
        {
            int limit = m_pinColumns * 2;
            int count = m_pinsExpanded ? m_windows11Pins.Count : Math.Min(limit, m_windows11Pins.Count);
            PinnedListHeaderGrid.Visibility = Windows11Pins.Visibility = count == 0 ? Visibility.Collapsed : Visibility.Visible;
            ShowMorePinned.Visibility = m_windows11Pins.Count > limit ? Visibility.Visible : Visibility.Collapsed;
            ShowMorePinnedButtonText.Text = m_pinsExpanded ? ShellText.Get("Show less") : ShellText.Get("Show more");
            PinChevron.Glyph = m_pinsExpanded ? "\uE70E" : "\uE70D";
            Windows11Pins.Height = Math.Ceiling(count / (double)m_pinColumns) * 84;
            SyncRows(Windows11PinnedApps, m_windows11Pins, count);
        }

        private void RefreshRecentRows()
        {
            Windows11Recommended.Visibility = m_recentApps.Count == 0 ? Visibility.Collapsed : Visibility.Visible;
            ShowMoreSuggestionsButton.Visibility = m_recentApps.Count > 4 ? Visibility.Visible : Visibility.Collapsed;
            RecentToggleLabel.Text = m_recentExpanded ? ShellText.Get("Show less") : ShellText.Get("Show all");
            RecentChevron.Glyph = m_recentExpanded ? "\uE76B" : "\uE76C";
            SyncRows(Windows11RecentApps, m_recentApps, m_recentExpanded ? m_recentApps.Count : Math.Min(4, m_recentApps.Count));
            SizeRecentGrid();
        }

        private void TogglePinned_Click(object sender, RoutedEventArgs e)
        {
            m_pinsExpanded = !m_pinsExpanded;
            RefreshPinnedRows();
        }

        private void ToggleRecent_Click(object sender, RoutedEventArgs e)
        {
            m_recentExpanded = !m_recentExpanded;
            RefreshRecentRows();
        }

        private void ChangeStartView_Click(object sender, RoutedEventArgs e)
        {
            if (!(sender is MenuFlyoutItem item) || !(item.Tag is string view) || view == m_startView) return;
            m_startView = view;
            ApplicationData.Current.LocalSettings.Values["Windows11.StartView"] = view;
            UpdateWindows11Start();
            StartViewButton.StartBringIntoView();
        }

        private void Windows11AlphabetHeader_Click(object sender, RoutedEventArgs e)
        {
            if (!(sender is Button header) || m_startView == "Category" || m_searching) return;
            m_windows11ShowAlphabet = true;
            AlphabetBack.Visibility = Visibility.Visible;
            Windows11AlphabetView.Visibility = Visibility.Visible;
            UpdateWindows11Alphabet(header.Tag as string);
            Windows11AllApps.Visibility = Visibility.Collapsed;
        }

        private void UpdateWindows11Alphabet(string focusedKey = null)
        {
            var available = m_windows11AppGroups.ToDictionary(group => group.Key, StringComparer.OrdinalIgnoreCase);
            var latin = "ABCDEFGHIJKLMNOPQRSTUVWXYZ".Select(letter => letter.ToString()).ToArray();
            var keys = new[] { "", "&", "#" }.Concat(latin)
                .Concat(m_windows11AppGroups.Select(group => group.Key)
                    .Where(key => key != "&" && key != "#" && key != Windows11AppGroup.OtherScripts &&
                                  !latin.Contains(key, StringComparer.OrdinalIgnoreCase)))
                .Concat(new[] { Windows11AppGroup.OtherScripts });

            var grid = Windows11AlphabetGrid;
            grid.Children.Clear();
            grid.RowDefinitions.Clear();
            grid.ColumnDefinitions.Clear();
            const int columns = 4;
            for (int column = 0; column < columns; column++)
                grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });

            var style = (Style)Resources["Windows11StartEntryStyle"];
            int index = 0;
            foreach (string key in keys)
            {
                bool recent = key.Length == 0;
                bool otherScripts = key == Windows11AppGroup.OtherScripts;
                var button = new Button
                {
                    Tag = key, Style = style, Width = 52, Height = 52, Margin = new Thickness(2),
                    Padding = new Thickness(0), CornerRadius = new CornerRadius(4), IsEnabled = available.ContainsKey(key),
                    Content = new TextBlock
                    {
                        Text = recent ? "\uE823" : otherScripts ? "\uE774" : key,
                        FontFamily = new FontFamily(recent || otherScripts ? "Segoe MDL2 Assets" : "Segoe UI"),
                        FontSize = 20
                    }
                };
                Windows.UI.Xaml.Automation.AutomationProperties.SetName(button,
                    recent ? ShellText.Get("Recently added") : otherScripts ? ShellText.Get("Other scripts") : key);
                button.Click += Windows11AlphabetLetter_Click;
                if (index % columns == 0)
                    grid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
                Grid.SetRow(button, index / columns);
                Grid.SetColumn(button, index % columns);
                grid.Children.Add(button);
                if (string.Equals(key, focusedKey, StringComparison.OrdinalIgnoreCase))
                    button.Focus(FocusState.Programmatic);
                index++;
            }
        }

        private void Windows11AlphabetLetter_Click(object sender, RoutedEventArgs e)
        {
            if (!(sender is Button button) || !(button.Tag is string key)) return;
            var group = m_windows11AppGroups.FirstOrDefault(item =>
                string.Equals(item.Key, key, StringComparison.OrdinalIgnoreCase));
            if (group == null || group.Count == 0) return;

            CloseWindows11Alphabet();
            Windows11AllApps.UpdateLayout();
            Windows11AllApps.ScrollIntoView(group[0], ScrollIntoViewAlignment.Leading);
        }

        private void Windows11AlphabetView_KeyDown(object sender, KeyRoutedEventArgs e)
        {
            if (e.Key != VirtualKey.Escape) return;
            e.Handled = true;
            CloseWindows11Alphabet();
        }

        private void CloseWindows11Alphabet()
        {
            m_windows11ShowAlphabet = false;
            Windows11AlphabetView.Visibility = Visibility.Collapsed;
            Windows11AllApps.Visibility = Visibility.Visible;
            AlphabetBack.Visibility = Visibility.Collapsed;
            Windows11AllApps.Focus(FocusState.Programmatic);
        }

        private void AlphabetBack_Click(object sender, RoutedEventArgs e) => CloseWindows11Alphabet();

        private async Task LaunchWindows11AppAsync(StartIconModel app)
        {
            if (app == null) return;
            m_categoryFlyout?.Hide();
            if (RecentEntries.Contains(app) && app.Data != null && OpenRecentFile != null)
            {
                startManager.RequestStartVisibilityChange(false);
                try
                {
                    var file = app.Data as StorageFile ??
                        await Windows.Storage.AccessCache.StorageApplicationPermissions.MostRecentlyUsedList.GetFileAsync((string)app.Data);
                    await OpenRecentFile(file, await file.GetParentAsync());
                }
                catch (Exception)
                {
                    RecentEntries.Remove(app);
                    SaveRecent();
                    await new ContentDialog { Title = ShellText.Get("Could not open this file."), CloseButtonText = "OK" }.ShowAsync();
                }
                return;
            }
            if (!string.IsNullOrEmpty(app.AppId))
            {
                RecentEntries.RemoveAll(entry => entry.AppId == app.AppId);
                RecentEntries.Insert(0, new StartIconModel { AppId = app.AppId });
                SaveRecent();
            }
            if (app.Data is WebAppDefinition webApp)
            {
                windowManager.Open(webApp);
                startManager.RequestStartVisibilityChange(false);
            }
            else await LaunchStartAppAsync(app);
            UpdateWindows11Start();
        }

        private async void Windows11App_Click(object sender, RoutedEventArgs e) =>
            await LaunchWindows11AppAsync((sender as FrameworkElement)?.DataContext as StartIconModel);

        private void Windows11App_RightTapped(object sender, RightTappedRoutedEventArgs e)
        {
            if (!(sender is FrameworkElement target) || !(target.DataContext is StartIconModel app)) return;
            var menu = new MenuFlyout();
            menu.Opened += ContextFlyout_Opened;
            menu.Closed += ContextFlyout_Closed;
            if (RecentEntries.Contains(app) && app.Data != null)
            {
                var remove = new MenuFlyoutItem { Text = ShellText.Get("Remove from Recent") };
                remove.Click += (s, args) => { RecentEntries.Remove(app); SaveRecent(); UpdateWindows11Start(); };
                menu.Items.Add(remove);
                menu.ShowAt(target);
                e.Handled = true;
                return;
            }
            var ids = GetWindows11PinIds();
            if (!string.IsNullOrEmpty(app.AppId))
            {
                bool pinned = ids.Contains(app.AppId);
                var pin = new MenuFlyoutItem { Text = pinned ? ShellText.Get("Unpin from Start") : ShellText.Get("Pin to Start") };
                pin.Click += (s, args) =>
                {
                    if (pinned) ids.Remove(app.AppId);
                    else if (!ids.Contains(app.AppId)) ids.Add(app.AppId);
                    ApplicationData.Current.LocalSettings.Values[Windows11PinsSetting] = string.Join("\n", ids);
                    ApplicationData.Current.LocalSettings.Values[StoreStartPinSeededKey] = true;
                    UpdateWindows11Start();
                };
                menu.Items.Add(pin);
            }
            if (app.Data is WebAppDefinition webApp)
            {
                var pin = new MenuFlyoutItem { Text = ShellText.Get("Pin to taskbar"), DataContext = webApp };
                pin.Click += PinWebApp_Click;
                menu.Items.Add(pin);
                var open = new MenuFlyoutItem { Text = webApp.NewInstanceText, DataContext = webApp };
                open.Click += NewWebAppWindow_Click;
                menu.Items.Add(open);
                var uninstall = new MenuFlyoutItem { Text = ShellText.Get("Uninstall"), DataContext = webApp };
                uninstall.Click += UninstallWebApp_Click;
                menu.Items.Add(uninstall);
            }
            else
            {
                var pin = new MenuFlyoutItem { DataContext = app };
                UpdateTaskbarPinMenuItem(pin, app);
                pin.Click += PinToTaskbar_Click;
                menu.Items.Add(pin);
            }
            var desktopShortcut = new MenuFlyoutItem { Text = ShellText.Get("Create desktop shortcut"), DataContext = app };
            desktopShortcut.Click += CreateDesktopShortcut_Click;
            menu.Items.Add(desktopShortcut);
            menu.ShowAt(target);
            e.Handled = true;
        }

        private void ApplyShellSkin()
        {
            bool windows11 = AppState.Instance.UseWindows11Skin;
            var skinVisibility = windows11 ? Visibility.Visible : Visibility.Collapsed;
            var legacyVisibility = windows11 ? Visibility.Collapsed : Visibility.Visible;

            Windows11StartPlate.Visibility = skinVisibility;
            Windows10XStartPlate.Visibility = legacyVisibility;
            Windows11StartBody.Visibility = skinVisibility;
            Windows10XContent.Visibility = legacyVisibility;
            Windows10XStartBody.Visibility = legacyVisibility;
            LegacyFooterSpacer.Visibility = legacyVisibility;
            AppsHeading.Text = windows11 ? ShellText.Get("Apps") : ShellText.Get("My apps");
            StartSurface.CornerRadius = new CornerRadius(windows11 ? 8 : 4);
            SearchRow.Height = new GridLength(windows11 ? 64 : 120);
            StartSurface.MaxHeight = windows11 ? 890 : 685;
            SearchPlate.MaxWidth = windows11 ? 770 : 640;
            SearchPlate.Height = windows11 ? 32 : 48;
            SearchPlate.Margin = windows11 ? new Thickness(33, 0, 33, 0) : new Thickness(40, 0, 40, 0);
            SearchPlate.CornerRadius = new CornerRadius(windows11 ? 16 : 3);
            Windows11SearchBackground.Visibility = skinVisibility;
            SearchIcon.Margin = windows11 ? new Thickness(14, 0, 0, 0) : new Thickness(17, 16, 0, 0);
            SearchIcon.VerticalAlignment = windows11 ? VerticalAlignment.Center : VerticalAlignment.Top;
            SearchIcon.FontSize = 16;
            SearchIcon.Opacity = windows11 ? 1 : 0.8;
            if (windows11) SearchPlate.Background = new SolidColorBrush(Windows.UI.Colors.Transparent);
            else
            {
                SearchPlate.Background = (Brush)Resources["WhiteTintBrushStrong"];
                SearchIcon.ClearValue(TextBlock.ForegroundProperty);
            }
            if (m_windows11SearchStyle != windows11)
            {
                m_windows11SearchStyle = windows11;
                AppListGrid.ItemsSource = windows11 ? null : m_filteredApps;
                WebAppListGrid.ItemsSource = windows11 ? null : m_filteredWebApps;
                if (windows11)
                {
                    AppSearchBox.ClearValue(FrameworkElement.StyleProperty);
                    AppSearchBox.BorderThickness = new Thickness(0);
                }
                else
                {
                    AppSearchBox.Style = (Style)Windows.UI.Xaml.Application.Current.Resources["TextBoxStyleBlack"];
                    AppSearchBox.ClearValue(Control.BorderThicknessProperty);
                }
            }
            AppSearchBox.Margin = windows11 ? new Thickness(6, 0, 8, 0) : new Thickness(10, 8, 10, 0);
            AppSearchBox.VerticalAlignment = windows11 ? VerticalAlignment.Center : VerticalAlignment.Top;
            AppSearchBox.PlaceholderText = windows11 ? ShellText.Get("Search for apps, settings, and documents") : ShellText.Get("Search the web or your devices");
            AppListShow.CornerRadius = new CornerRadius(windows11 ? 5 : 10);
            PowerButton.Width = SettingsButton.Width = windows11 ? 48 : 75;

            if (windows11)
            {
                StartSurface.MinHeight = 0;
                UpdateSearchPlate();
                UpdateWindows11Start();
            }
        }

        public StartMenuViewModel ViewModel => (StartMenuViewModel)this.DataContext;

        internal async Task RefreshWin32ShortcutsAsync()
        {
            if (AppState.Instance.UseWindows11Skin && !m_searching)
            {
                m_windows11ShowAlphabet = false;
                UpdateWindows11Start();
                StartHomeHeader.StartBringIntoView();
            }
            if (m_shortcutsLoading) return;
            m_shortcutsLoading = true;
            try
            {
                m_shortcuts = await Win32StartShortcuts.ReadAsync();
                RefreshSearchResults();
                await Win32StartShortcuts.LoadIconsAsync(m_shortcuts);
            }
            catch (Exception exception)
            {
                factoryos_10x_shell.Services.Helpers.ShellDiagnostics.WriteDebug("Start shortcut scan failed: " + exception.Message);
            }
            finally
            {
                m_shortcutsLoading = false;
            }
        }

        internal void FocusTaskbarSearch()
        {
            if (!startManager.IsStartOpen || AppSearchBox.FocusState != FocusState.Unfocused) return;
            try
            {
                UpdateSearchKeyboardPolicy();
                ShellDiagnostics.RecordCheckpoint("Taskbar Search: requesting field focus");
                bool focused = AppSearchBox.Focus(FocusState.Programmatic);
                ShellDiagnostics.RecordCheckpoint($"Taskbar Search: field focus returned {focused}");
            }
            catch (COMException error)
            {
                ShellDiagnostics.RecordException("Taskbar Search: assigning focus to search field", error);
            }
        }


        private bool UpdateSearchKeyboardPolicy()
        {
            bool physicalKeyboard = new KeyboardCapabilities().KeyboardPresent != 0;
            AppSearchBox.PreventKeyboardDisplayOnProgrammaticFocus = physicalKeyboard;
            return physicalKeyboard;
        }

        private void SearchFocusLost(object sender, RoutedEventArgs e) => UpdateSearchPlate();
        private void SearchHoverChanged(object sender, PointerRoutedEventArgs e)
        {
            var point = e.GetCurrentPoint(SearchPlate).Position;
            m_searchHover = point.X >= 0 && point.X < SearchPlate.ActualWidth && point.Y >= 0 && point.Y < SearchPlate.ActualHeight;
            UpdateSearchPlate();
        }
        private bool m_searchHover;

        private void UpdateSearchPlate()
        {
            if (AppSearchBox == null || !AppState.Instance.UseWindows11Skin) return;
            bool dark = ActualTheme == ElementTheme.Dark;
            bool focused = AppSearchBox.FocusState != FocusState.Unfocused;
            var ink = dark ? Windows.UI.Colors.White : Windows.UI.Colors.Black;
            var fill = focused ? (dark ? Windows.UI.Color.FromArgb(255, 31, 34, 40) : Windows.UI.Colors.White)
                               : Windows.UI.Color.FromArgb((byte)(m_searchHover ? 24 : 15), ink.R, ink.G, ink.B);
            Windows11SearchBackground.Background = new SolidColorBrush(fill);
            Windows11SearchBackground.BorderBrush = new SolidColorBrush(
                Windows.UI.Color.FromArgb((byte)(focused ? 34 : 0), ink.R, ink.G, ink.B));
            SearchIcon.Foreground = new SolidColorBrush(ink);
            if (focused)
            {
                var gradient = new LinearGradientBrush { StartPoint = new Point(0, 0), EndPoint = new Point(1, 1) };
                gradient.GradientStops.Add(new GradientStop { Color = Windows.UI.Color.FromArgb(255, 0, 192, 122), Offset = 0 });
                gradient.GradientStops.Add(new GradientStop { Color = Windows.UI.Color.FromArgb(255, 0, 131, 255), Offset = 1 });
                SearchIcon.Foreground = gradient;
            }
        }

        private void AppSearchBox_PointerPressed(object sender, PointerRoutedEventArgs e)
        {
            UpdateSearchKeyboardPolicy();
        }

        private async void AppSearchBox_GotFocus(object sender, RoutedEventArgs e)
        {
            UpdateSearchPlate();
            if (!startManager.IsStartOpen || !UpdateSearchKeyboardPolicy()) return;
            // Let the platform finish assigning focus before interacting with the input pane.
            await Task.Delay(150);
            if (startManager.IsStartOpen && AppSearchBox.FocusState != FocusState.Unfocused && UpdateSearchKeyboardPolicy())
                TryHideSearchKeyboard();
        }

        private async void SearchInputPane_Showing(InputPane sender, InputPaneVisibilityEventArgs args)
        {
            if (!startManager.IsStartOpen || AppSearchBox.FocusState == FocusState.Unfocused || !UpdateSearchKeyboardPolicy()) return;
            await Dispatcher.RunAsync(Windows.UI.Core.CoreDispatcherPriority.Normal, () =>
            {
                if (startManager.IsStartOpen && AppSearchBox.FocusState != FocusState.Unfocused && UpdateSearchKeyboardPolicy())
                    TryHideSearchKeyboard();
            });
        }

        private void TryHideSearchKeyboard()
        {
            try
            {
                m_searchInputPane?.TryHide();
            }
            catch (COMException error)
            {
                ShellDiagnostics.RecordException("Start Search: dismissing input pane", error);
            }
        }

        private void WebAppCatalogChanged(object sender, EventArgs e)
        {
            m_webAppIcons.Clear();
            QueueSearchRefresh();
        }

        private void SearchSource_CollectionChanged(object sender, NotifyCollectionChangedEventArgs e)
        {
            if (ReferenceEquals(sender, ViewModel.WebApps)) m_webAppIcons.Clear();
            QueueSearchRefresh();
        }

        private async void QueueSearchRefresh()
        {
            if (m_refreshQueued) return;
            m_refreshQueued = true;
            try
            {
                await Dispatcher.RunAsync(Windows.UI.Core.CoreDispatcherPriority.Low, () =>
                {
                    m_refreshQueued = false;
                    if (!IsLoaded) return;
                    RefreshSearchResults();
                    int visibleCount = AppListGrid.Items.Count;
                    if (AppState.Instance.UseWindows11Skin)
                        visibleCount = Windows11AllApps.Items.Count;
                    (appHelper as factoryos_10x_shell.Services.Helpers.AppHelper)?.RecordStartMenuProjection(
                        m_filteredApps, visibleCount, m_searching);
                });
            }
            finally { m_refreshQueued = false; }
        }

        private void AppSearchBox_TextChanged(object sender, TextChangedEventArgs e)
        {
            if (appHelper != null && DataContext != null) RefreshSearchResults();
        }

        private void RefreshSearchResults()
        {
            string query = (AppSearchBox.Text ?? string.Empty).Trim();
            bool searching = query.Length != 0;
            // Filtering changes the content's desired height. Keep the menu
            // at its pre-search height, with results scrolling inside it.
            if (searching && !m_searching && !AppState.Instance.UseWindows11Skin)
                StartSurface.MinHeight = StartSurface.ActualHeight;
            else if (!searching && m_searching)
                StartSurface.MinHeight = 0;
            m_searching = searching;
            bool Matches(string name) => !searching || ShellText.FormattingCulture.CompareInfo.IndexOf(
                name ?? string.Empty, query, CompareOptions.IgnoreCase | CompareOptions.IgnoreNonSpace) >= 0;

            m_filteredApps = ViewModel.StartIcons.Concat(m_shortcuts).Where(app => Matches(app.IconName)).ToList();
            m_filteredWebApps = ViewModel.WebApps.Where(app => Matches(app.Name)).ToList();

            ViewModel.AppsListGridHeight = searching || startManager.IsAppsListExpanded ? double.NaN : 310;
            AppListShow.Visibility = searching ? Visibility.Collapsed : Visibility.Visible;
            WebAppsSection.Visibility = searching && m_filteredWebApps.Count == 0
                ? Visibility.Collapsed : Visibility.Visible;
            NoSearchResults.Visibility = searching && m_filteredApps.Count == 0 && m_filteredWebApps.Count == 0
                ? Visibility.Visible : Visibility.Collapsed;

            if (AppState.Instance.UseWindows11Skin)
                UpdateWindows11Start();
            else
            {
                AppListGrid.ItemsSource = m_filteredApps;
                WebAppListGrid.ItemsSource = m_filteredWebApps;
            }
        }

        private async void AppSearchBox_KeyDown(object sender, KeyRoutedEventArgs e)
        {
            if (e.Key == VirtualKey.Escape)
            {
                AppSearchBox.Text = string.Empty;
                e.Handled = true;
            }
            else if (e.Key == VirtualKey.Enter && !string.IsNullOrWhiteSpace(AppSearchBox.Text))
            {
                e.Handled = true;
                if (AppState.Instance.UseWindows11Skin && m_searching)
                    await LaunchWindows11AppAsync(m_windows11SearchResults.FirstOrDefault());
                else if (m_filteredApps.Count > 0) await LaunchStartAppAsync(m_filteredApps[0]);
                else if (m_filteredWebApps.Count > 0)
                {
                    windowManager.Open(m_filteredWebApps[0]);
                    startManager.RequestStartVisibilityChange(false);
                }
            }
        }


        private async void AppButton_Click(object sender, RoutedEventArgs e)
        {
            await LaunchStartAppAsync(((FrameworkElement)sender).DataContext as StartIconModel);
        }

        private async Task LaunchStartAppAsync(StartIconModel model)
        {
            if (model == null) return;
            if (await DesktopItems.LaunchAppAsync(model, appHelper, true) || !(model.Data is Win32StartShortcut))
                startManager.RequestStartVisibilityChange(false);
        }

        private void PinToTaskbar_Click(object sender, RoutedEventArgs e)
        {
            if (!(sender is MenuFlyoutItem item) || !(item.DataContext is StartIconModel app) ||
                string.IsNullOrWhiteSpace(app.AppId)) return;

            var pinned = FindTaskbarPin(app);
            if (pinned == null)
                appHelper.TaskbarIcons.Add(app);
            else
                appHelper.TaskbarIcons.Remove(pinned);

            appHelper.SaveTaskbarPinnedApps(appHelper.TaskbarIcons.ToList());
        }

        private StartIconModel FindTaskbarPin(StartIconModel app) =>
            appHelper.TaskbarIcons.FirstOrDefault(item =>
                string.Equals(item.AppId, app.AppId, StringComparison.OrdinalIgnoreCase));

        private void UpdateTaskbarPinMenuItem(MenuFlyoutItem item, StartIconModel app) =>
            item.Text = FindTaskbarPin(app) == null ? ShellText.Get("Pin to taskbar") : ShellText.Get("Unpin from taskbar");

        private void RefreshAccount()
        {
            var profile = LocalProfile.Current;
            AccountName.Text = LegacyAccountName.Text = profile?["Name"] as string ?? "Desktop Mode";
            LegacyAccountButton.Visibility = profile == null ? Visibility.Collapsed : Visibility.Visible;
            var photo = LocalProfile.Photo();
            Avatar.Fill = LegacyAvatar.Fill = photo;
            AvatarGlyph.Visibility = LegacyAvatarGlyph.Visibility = photo == null ? Visibility.Visible : Visibility.Collapsed;
        }

        private void Account_Click(object sender, RoutedEventArgs e)
        {
            if (!LocalProfile.Exists)
            {
                SettingsButton_click(sender, e);
                return;
            }
            var menu = new MenuFlyout();
            var lockItem = new MenuFlyoutItem { Text = ShellText.Get("Lock"), Icon = new FontIcon { Glyph = "\uE72E" } };
            lockItem.Click += (s, args) =>
            {
                startManager.RequestStartVisibilityChange(false);
                if ((Window.Current.Content as Frame)?.Content is MainPage shell)
                    shell.LockDesktop();
            };
            menu.Items.Add(lockItem);
            menu.Opened += ContextFlyout_Opened;
            menu.Closed += ContextFlyout_Closed;
            menu.ShowAt((Button)sender);
        }

        private async void PowerButton_click(object sender, RoutedEventArgs e)
        {
            await Launcher.LaunchUriAsync(new Uri("powerdialogcomponent:"));
        }

        private async void InstallWebAppButton_Click(object sender, RoutedEventArgs e)
        {
            var nameBox = new TextBox { PlaceholderText = ShellText.Get("App name (optional)") };
            var urlBox = new TextBox { PlaceholderText = "https://example.com" };
            var browserBox = new ComboBox { Header = "Open with", HorizontalAlignment = HorizontalAlignment.Stretch };
            browserBox.Items.Add("Edge WebView2");
            browserBox.Items.Add("Strawfox app (tab)");
            browserBox.Items.Add("Strawfox app window");
            browserBox.SelectedIndex = 2;
            var panel = new StackPanel { Spacing = 10 };
            panel.Children.Add(nameBox);
            panel.Children.Add(urlBox);
            panel.Children.Add(browserBox);
            var dialog = new ContentDialog { Title = ShellText.Get("Install web app"), Content = panel, PrimaryButtonText = ShellText.Get("Install"), CloseButtonText = ShellText.Get("Cancel") };
            ContentDialogResult installResult;
            MainPage.SetPopupCursorVisibility(true);
            try { installResult = await dialog.ShowAsync(); }
            finally { MainPage.SetPopupCursorVisibility(false); }
            if (installResult != ContentDialogResult.Primary) return;

            try
            {
                var app = await webAppService.InstallAsync(nameBox.Text, urlBox.Text, browserBox.SelectedIndex != 0, browserBox.SelectedIndex == 2);
                windowManager.Open(app);
                startManager.RequestStartVisibilityChange(false);
            }
            catch (ArgumentException exception)
            {
                await new ContentDialog { Title = ShellText.Get("Invalid address"), Content = exception.Message, CloseButtonText = "OK" }.ShowAsync();
            }
        }

        private void WebAppButton_Click(object sender, RoutedEventArgs e)
        {
            if (((FrameworkElement)sender).DataContext is WebAppDefinition app)
            {
                windowManager.Open(app);
                startManager.RequestStartVisibilityChange(false);
            }
        }

        private void FilesButton_Click(object sender, RoutedEventArgs e)
        {
            AppState.Instance.RequestFilesOpen(true);
            startManager.RequestStartVisibilityChange(false);
        }

        private void PinWebApp_Click(object sender, RoutedEventArgs e)
        {
            if (((FrameworkElement)sender).DataContext is WebAppDefinition app)
                webAppService.SetPinned(app, true);
        }

        private void NewWebAppWindow_Click(object sender, RoutedEventArgs e)
        {
            if (((FrameworkElement)sender).DataContext is WebAppDefinition app)
            {
                windowManager.OpenNewWindow(app);
                startManager.RequestStartVisibilityChange(false);
            }
        }

        private void UninstallWebApp_Click(object sender, RoutedEventArgs e)
        {
            if (!(((FrameworkElement)sender).DataContext is WebAppDefinition app)) return;
            foreach (var window in windowManager.Windows.Where(window => window.App.Id == app.Id).ToList())
                windowManager.Close(window);
            webAppService.Uninstall(app);
        }

        private void SettingsButton_click(object sender, RoutedEventArgs e)
        {
            AppState.Instance.RequestSettingsOpen();
            startManager.RequestStartVisibilityChange(false);
        }

        private async void CreateDesktopShortcut_Click(object sender, RoutedEventArgs e)
        {
            if (!(sender is MenuFlyoutItem item)) return;
            try
            {
                if (item.DataContext is StartIconModel app)
                {
                    await InstalledAppIcon.SaveAsync(app.AppId, app.IconBytes);
                    await DesktopItems.CreateShortcutAsync(app.AppId, app.IconName);
                }
                else if (item.DataContext is WebAppDefinition webApp)
                    await DesktopItems.CreateShortcutAsync("web:" + webApp.Id, webApp.Name);
            }
            catch (Exception error)
            {
                ShellDiagnostics.RecordException("Creating desktop shortcut", error);
                await new ContentDialog { Title = ShellText.Get("Could not create desktop shortcut"), CloseButtonText = "OK" }.ShowAsync();
            }
        }

        private void ContextFlyout_Opened(object sender, object e)
        {
            if (sender is MenuFlyout flyout)
            {
                foreach (var shortcut in flyout.Items.OfType<MenuFlyoutItem>().Where(item => Equals(item.Tag, "DesktopShortcut")))
                    shortcut.DataContext = (flyout.Target as FrameworkElement)?.DataContext;
            }
            if (!AppState.Instance.UseWindows11Skin && sender is MenuFlyout menu &&
                menu.Items.FirstOrDefault() is MenuFlyoutItem item &&
                ((menu.Target as FrameworkElement)?.DataContext ?? item.DataContext) is StartIconModel app)
            {
                item.DataContext = app;
                UpdateTaskbarPinMenuItem(item, app);
            }
            MainPage.SetPopupCursorVisibility(true);
        }
        private void ContextFlyout_Closed(object sender, object e) => MainPage.SetPopupCursorVisibility(false);

    }

    public sealed class StartCategoryCard
    {
        public StartCategoryCard(Windows11AppGroup group)
        {
            Title = group.Key;
            Apps = group;
            Preview = group.Take(9).ToList();
        }
        public string Title { get; }
        public IReadOnlyList<StartIconModel> Preview { get; }
        public Windows11AppGroup Apps { get; }
    }

    public sealed class Windows11AppGroup : List<StartIconModel>
    {
        public Windows11AppGroup(string key, IEnumerable<StartIconModel> apps, bool tiles = false) : base(apps)
        {
            Key = key;
            HeaderInset = tiles ? new Thickness(20, 9, 52, 0) : new Thickness(52, 9, 54, 0);
        }

        public Thickness HeaderInset { get; }
        internal const string OtherScripts = "Other scripts";
        public string Key { get; }
        public string Label => Key == OtherScripts ? "\uE774" : Key;
        public FontFamily LabelFontFamily => new FontFamily(Key == OtherScripts ? "Segoe MDL2 Assets" : "Segoe UI");
    }

}
