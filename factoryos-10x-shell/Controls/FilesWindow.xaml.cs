using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using factoryos_10x_shell.Library.Services.WebApps;
using factoryos_10x_shell.Services.Files;
using factoryos_10x_shell.Services.Win32;
using Microsoft.Extensions.DependencyInjection;
using Windows.Storage;
using Windows.Storage.AccessCache;
using Windows.Storage.FileProperties;
using Windows.Storage.Pickers;
using Windows.System;
using Windows.UI.Core;
using Windows.UI.Xaml;
using Windows.UI.Xaml.Controls;
using Windows.UI.Xaml.Controls.Primitives;
using Windows.UI.Xaml.Input;
using Windows.UI.Xaml.Media;
using Windows.UI.Xaml.Media.Imaging;
using Windows.Foundation;
using factoryos_10x_shell.Services.Helpers;
using factoryos_10x_shell;
using Muxc = Microsoft.UI.Xaml.Controls;

namespace factoryos_10x_shell.Controls
{
    public sealed partial class FilesWindow : UserControl
    {
        private bool m_fileDragCursorRequested;
        private FileEntry m_fileDragCandidate;
        private ListViewItem m_fileDragRow;
        private Point m_fileDragOrigin;
        private uint m_fileDragPointerId;
        private bool m_fileDragInProgress;
        private List<FileEntry> m_dragEntries;

        private const string ViewKey = "Files.ViewMode";
        private string m_viewMode = "Details";
        private Windows.UI.Xaml.Input.Pointer m_boxPointer;
        private Point m_boxStart;
        private HashSet<FileEntry> m_boxOriginal;
        private bool m_boxToggle, m_boxUpdating;

        private void ViewMode_Click(object sender, RoutedEventArgs e)
        {
            string mode = (string)((ToggleMenuFlyoutItem)sender).Tag;
            SetViewMode(mode);
            ApplicationData.Current.LocalSettings.Values[ViewKey] = mode;
        }

        private void SetViewMode(string mode)
        {
            var choices = ViewMenu.Items.OfType<ToggleMenuFlyoutItem>();
            if (!choices.Any(item => (string)item.Tag == mode)) mode = "Details";
            foreach (var item in choices) item.IsChecked = (string)item.Tag == mode;
            if (mode == m_viewMode) return;
            EndSelectionBox();
            var selected = ItemsList.SelectedItems.OfType<FileEntry>().ToArray();
            bool details = mode == "Details";
            m_viewMode = mode;
            ColumnHeaders.Visibility = details && HomeHeader.Visibility != Visibility.Visible
                ? Visibility.Visible : Visibility.Collapsed;
            ItemsList.ItemTemplate = (DataTemplate)Resources[mode + "Template"];
            ItemsList.ItemsPanel = (ItemsPanelTemplate)Resources[mode + "Panel"];
            foreach (var item in selected)
                if (!ItemsList.SelectedItems.Contains(item)) ItemsList.SelectedItems.Add(item);
            if (selected.Length > 0) ItemsList.ScrollIntoView(selected[0]);
        }

        private void BeginSelectionBox(PointerRoutedEventArgs e, Point point)
        {
            var source = e.OriginalSource as DependencyObject;
            if (m_boxPointer != null || FindVisualAncestor<ScrollBar>(source) != null ||
                FindVisualAncestor<ButtonBase>(source) != null ||
                FindVisualAncestor<StackPanel>(source) == HomeHeader ||
                !ItemsList.CapturePointer(e.Pointer)) return;
            m_boxPointer = e.Pointer;
            m_boxStart = point;
            m_boxToggle = (e.KeyModifiers & VirtualKeyModifiers.Control) != 0;
            bool keep = m_boxToggle || (e.KeyModifiers & VirtualKeyModifiers.Shift) != 0;
            m_boxOriginal = keep ? new HashSet<FileEntry>(ItemsList.SelectedItems.OfType<FileEntry>())
                                 : new HashSet<FileEntry>();
            if (!keep) ItemsList.SelectedItems.Clear();
            ItemsList.Focus(FocusState.Pointer);
            e.Handled = true;
        }

        private void MoveSelectionBox(PointerRoutedEventArgs e)
        {
            var point = e.GetCurrentPoint(ItemsList);
            if (!point.Properties.IsLeftButtonPressed) { EndSelectionBox(); return; }
            double x = Math.Max(0, Math.Min(ItemsList.ActualWidth, point.Position.X));
            double y = Math.Max(0, Math.Min(ItemsList.ActualHeight, point.Position.Y));
            var area = new Rect(Math.Min(m_boxStart.X, x), Math.Min(m_boxStart.Y, y),
                Math.Abs(x - m_boxStart.X), Math.Abs(y - m_boxStart.Y));
            if (SelectionBox.Visibility != Visibility.Visible && area.Width < 3 && area.Height < 3) return;
            Canvas.SetLeft(SelectionBox, area.Left);
            Canvas.SetTop(SelectionBox, area.Top);
            SelectionBox.Width = area.Width;
            SelectionBox.Height = area.Height;
            SelectionBox.Visibility = Visibility.Visible;
            e.Handled = true;

            // Inspect realized containers only, keeping off-screen selections intact.
            var panel = ItemsList.ItemsPanelRoot;
            if (panel == null) return;
            bool changed = false;
            m_boxUpdating = true;
            try
            {
                foreach (var row in panel.Children.OfType<ListViewItem>())
                {
                    if (!(ItemsList.ItemFromContainer(row) is FileEntry entry)) continue;
                    var pos = row.TransformToVisual(ItemsList).TransformPoint(new Point());
                    bool hit = pos.X < area.Right && pos.Y < area.Bottom &&
                        pos.X + row.ActualWidth > area.Left && pos.Y + row.ActualHeight > area.Top;
                    bool original = m_boxOriginal.Contains(entry);
                    bool select = m_boxToggle ? original != hit : original || hit;
                    if (row.IsSelected == select) continue;
                    if (select) ItemsList.SelectedItems.Add(entry);
                    else ItemsList.SelectedItems.Remove(entry);
                    changed = true;
                }
            }
            finally
            {
                m_boxUpdating = false;
                if (changed) UpdateStatus();
            }
        }

        private void EndSelectionBox()
        {
            var pointer = m_boxPointer;
            if (pointer == null) return;
            m_boxPointer = null;
            m_boxOriginal = null;
            SelectionBox.Visibility = Visibility.Collapsed;
            ItemsList.ReleasePointerCapture(pointer);
        }

        private void ItemsList_FilePointerPressed(object sender, PointerRoutedEventArgs e)
        {
            if (m_fileDragInProgress) return;
            m_fileDragCandidate = null;
            var point = e.GetCurrentPoint(ItemsList);
            if (e.Pointer.PointerDeviceType != Windows.Devices.Input.PointerDeviceType.Mouse ||
                !point.Properties.IsLeftButtonPressed) return;
            var row = FindVisualAncestor<ListViewItem>(e.OriginalSource as DependencyObject);
            if (row == null)
            {
                BeginSelectionBox(e, point.Position);
                return;
            }
            int index = ItemsList.IndexFromContainer(row);
            if (index < 0 || !(ItemsList.Items[index] is FileEntry entry) || entry.IsDirectory) return;
            m_fileDragCandidate = entry;
            m_fileDragRow = row;
            m_fileDragOrigin = point.Position;
            m_fileDragPointerId = e.Pointer.PointerId;
        }

        private async void ItemsList_FilePointerMoved(object sender, PointerRoutedEventArgs e)
        {
            if (m_boxPointer?.PointerId == e.Pointer.PointerId)
            {
                MoveSelectionBox(e);
                return;
            }
            if (m_fileDragInProgress || m_fileDragCandidate == null || e.Pointer.PointerId != m_fileDragPointerId) return;
            var point = e.GetCurrentPoint(ItemsList);
            if (!point.Properties.IsLeftButtonPressed) { m_fileDragCandidate = null; return; }
            double dx = point.Position.X - m_fileDragOrigin.X;
            double dy = point.Position.Y - m_fileDragOrigin.Y;
            if (dx * dx + dy * dy < 36) return;

            FileEntry candidate = m_fileDragCandidate;
            if (!ReferenceEquals(ItemsList.ItemFromContainer(m_fileDragRow), candidate))
            {
                m_fileDragCandidate = null;
                return;
            }
            // Use the item visual as the source so the drag preview contains
            // one row, rather than a screenshot of the entire file list.
            UIElement source = m_fileDragRow.ContentTemplateRoot ?? (UIElement)m_fileDragRow;
            m_fileDragCandidate = null;
            var selection = ItemsList.SelectedItems.OfType<FileEntry>().ToList();
            if (!selection.Contains(candidate)) selection = new List<FileEntry> { candidate };
            m_dragEntries = selection.Where(entry => !entry.IsDirectory).ToList();
            if (m_dragEntries.Count == 0) return;
            m_fileDragInProgress = true;
            source.DragStarting += ItemsList_DragStarting;
            e.Handled = true;
            try
            {
                LogFileDrag("start requested; files=" + m_dragEntries.Count);
                var result = await source.StartDragAsync(e.GetCurrentPoint(source));
                LogFileDrag("completed; result=" + result);
            }
            catch (Exception exception)
            {
                LogFileDrag($"start failed; type={exception.GetType().Name}; HRESULT=0x{exception.HResult:X8}");
            }
            finally
            {
                source.DragStarting -= ItemsList_DragStarting;
                FirefoxWindow.EndFileDrag();
                if (m_fileDragCursorRequested) MainPage.SetPopupCursorVisibility(false);
                m_fileDragCursorRequested = false;
                m_fileDragInProgress = false;
                m_dragEntries = null;
            }
        }

        private void ItemsList_FilePointerReleased(object sender, PointerRoutedEventArgs e)
        {
            if (m_boxPointer?.PointerId == e.Pointer.PointerId) EndSelectionBox();
            if (e.Pointer.PointerId == m_fileDragPointerId) m_fileDragCandidate = null;
        }

        private async void ItemsList_DragStarting(UIElement sender, DragStartingEventArgs e)
        {
            if (!m_fileDragInProgress || m_dragEntries == null || m_dragEntries.Count == 0)
            { e.Cancel = true; return; }
            var deferral = e.GetDeferral();
            try
            {
                var files = await StorageItemsAsync(m_dragEntries);
                if (files.Count != m_dragEntries.Count) { e.Cancel = true; return; }
                e.Cancel = false;
                e.AllowedOperations = Windows.ApplicationModel.DataTransfer.DataPackageOperation.Copy;
                e.Data.SetStorageItems(files, true);
                e.Data.RequestedOperation = Windows.ApplicationModel.DataTransfer.DataPackageOperation.Copy;
                FirefoxWindow.BeginFileDrag();
                LogFileDrag("DragStarting; storage items supplied");
                if (!m_fileDragCursorRequested &&
                    Windows.System.Profile.AnalyticsInfo.VersionInfo.DeviceFamily != "Windows.Xbox")
                {
                    m_fileDragCursorRequested = true;
                    MainPage.SetPopupCursorVisibility(true);
                }
            }
            catch (Exception error)
            {
                e.Cancel = true;
                ShellDiagnostics.RecordException("Preparing Files drag", error);
            }
            finally { deferral.Complete(); }
        }

        private static void LogFileDrag(string detail)
        {
            if (!ShellDiagnostics.IsLoggingEnabled) return;
            factoryos_10x_shell.Services.Helpers.ShellDiagnostics.WriteDebug("[FilesDrag] " + detail);
            try
            {
                string path = System.IO.Path.Combine(ApplicationData.Current.LocalFolder.Path, "Files-drag-drop.log");
                string line = DateTimeOffset.Now.ToString("O") + " " + detail + System.Environment.NewLine;
                _ = Task.Run(() => { try { if (ShellDiagnostics.IsLoggingEnabled) System.IO.File.AppendAllText(path, line); } catch (Exception) { } });
            }
            catch (Exception) { }
        }

        private const string MountPrefix = "CoreShell.Files.Mount.";
        private const string RemovableMediaNameKey = "CoreShell.Files.RemovableMediaName";
        private readonly List<NavigationViewItem> m_logicalDriveItems = new List<NavigationViewItem>();
        private bool m_loadingLogicalDrives;
        private StorageFolder m_currentFolder;
        private FolderLocation m_parentLocation;
        private string m_currentDisplayName = "Home";
        private Stack<FolderLocation> m_history = new Stack<FolderLocation>();
        private Stack<FolderLocation> m_forwardHistory = new Stack<FolderLocation>();
        private FileTabState m_activeTab;
        private bool m_switchingTabs;
        private int m_navigationRequestRevision;
        private int m_folderLoadRevision;
        private readonly List<FileEntry> m_clipboardEntries = new List<FileEntry>();
        private bool m_cutOperation;
        private bool m_cutPasteInProgress;
        private bool m_deletePromptOpen;
        private bool m_refreshFolderOnRestore;
        private int m_clipboardRevision;
        private IReadOnlyList<FileEntry> m_items = Array.Empty<FileEntry>();
        private IReadOnlyList<FileEntry> m_allItems = Array.Empty<FileEntry>();
        private readonly SemaphoreSlim m_thumbnailSlots = new SemaphoreSlim(3, 3);
        private readonly Dictionary<string, ImageSource> m_listingIcons = new Dictionary<string, ImageSource>(StringComparer.Ordinal);
        private static readonly string[] FileSizeUnits = { "B", "KB", "MB", "GB", "TB" };
        private bool m_dragging;
        private UIElement m_dragSurface;
        private bool m_resizing;
        private bool m_maximized;
        private WindowResizeCorner m_resizeCorner;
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

        public FilesWindow()
        {
            InitializeComponent();
            Loaded += (s, e) => {
                if (m_workspaceHost != null) m_workspaceHost.SizeChanged -= Workspace_SizeChanged;
                m_workspaceHost = VisualTreeHelper.GetParent(this) as Canvas;
                if (m_workspaceHost != null) m_workspaceHost.SizeChanged += Workspace_SizeChanged;
            };
            Unloaded += (s, e) => {
                if (m_workspaceHost != null) m_workspaceHost.SizeChanged -= Workspace_SizeChanged;
                m_workspaceHost = null;
            };
            // ListView handles row pointer events internally. Observe handled
            // events too so its selection/capture does not hide the mouse gesture.
            ItemsList.AddHandler(UIElement.PointerPressedEvent, new PointerEventHandler(ItemsList_FilePointerPressed), true);
            ItemsList.AddHandler(UIElement.PointerMovedEvent, new PointerEventHandler(ItemsList_FilePointerMoved), true);
            ItemsList.AddHandler(UIElement.PointerReleasedEvent, new PointerEventHandler(ItemsList_FilePointerReleased), true);
            ItemsList.AddHandler(UIElement.PointerCanceledEvent, new PointerEventHandler(ItemsList_FilePointerReleased), true);
            ItemsList.ItemsSource = m_items;
            LocationsNavigation.SelectedItem = HomeNavigationItem;
            RestoreRemovableMediaName();
            _ = RefreshLogicalDrivesAsync();
            ItemsList.PointerCaptureLost += (sender, args) =>
            {
                if (m_boxPointer?.PointerId == args.Pointer.PointerId) EndSelectionBox();
            };
            ItemsList.Unloaded += (sender, args) => EndSelectionBox();
            SetViewMode(ApplicationData.Current.LocalSettings.Values[ViewKey] as string);
            InitializeStartPage();
            CreateInitialTab();
            FileOperationService.Instance.OperationCompleted += RefreshAfterFileOperation;
        }

        private void ShowFilesSettings(bool show)
        {
            SettingsPage.Visibility = show ? Visibility.Visible : Visibility.Collapsed;
            FileCommands.Visibility = AddressBar.Visibility = FilesStatusBar.Visibility =
                show ? Visibility.Collapsed : Visibility.Visible;
        }

        // Keep the library identifiers distinct from user-created folder names.
        private readonly Dictionary<string, StorageFolder> m_libraryRoots = new Dictionary<string, StorageFolder>();
        private const string StartPageKey = "Files.StartPage";
        private static readonly string[] StartPages =
            { "Home", "Desktop", "Downloads", "Documents", "Pictures", "Music", "Videos" };

        private string PreferredPage()
        {
            string saved = ApplicationData.Current.LocalSettings.Values[StartPageKey] as string;
            return StartPages.Contains(saved) ? saved : "Home";
        }

        private static Uri FolderIcon(string name) => new Uri(
            "ms-appx:///Assets/Files/Windows11Icons/folders/" +
            (name == "Home" ? "Home" : StartPages.Contains(name) ? name.ToLowerInvariant() : "folder") + ".ico");

        private void InitializeStartPage()
        {
            StartLocation.ItemsSource = StartPages.Select(ShellText.Get).ToArray();
            StartLocation.SelectedIndex = Array.IndexOf(StartPages, PreferredPage());
            StartLocation.SelectionChanged += (sender, args) =>
            {
                if (StartLocation.SelectedIndex >= 0)
                    ApplicationData.Current.LocalSettings.Values[StartPageKey] = StartPages[StartLocation.SelectedIndex];
            };
            foreach (string page in StartPages.Skip(1))
            {
                var row = new Grid { ColumnSpacing = 12 };
                row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
                row.ColumnDefinitions.Add(new ColumnDefinition());
                row.Children.Add(new Image { Width = 42, Height = 42, Source = new BitmapImage(FolderIcon(page)) });
                var labels = new StackPanel { VerticalAlignment = VerticalAlignment.Center };
                labels.Children.Add(new TextBlock { Text = ShellText.Get(page), FontSize = 12, TextTrimming = TextTrimming.CharacterEllipsis });
                labels.Children.Add(new TextBlock { Text = ShellText.Get("Pinned"), FontSize = 12, Opacity = 0.7 });
                Grid.SetColumn(labels, 1);
                row.Children.Add(labels);
                var button = new Button
                {
                    Content = row, Tag = page, Height = 60, Background = new SolidColorBrush(Windows.UI.Colors.Transparent),
                    HorizontalAlignment = HorizontalAlignment.Stretch, HorizontalContentAlignment = HorizontalAlignment.Stretch
                };
                button.Click += async (sender, args) => await OpenLibraryAsync(page);
                QuickFolders.Children.Add(button);
            }
            LayoutQuickFolders(QuickFolders.ActualWidth);
        }

        private void ToggleQuickAccess_Click(object sender, RoutedEventArgs e)
        {
            bool expand = QuickFolders.Visibility == Visibility.Collapsed;
            QuickFolders.Visibility = expand ? Visibility.Visible : Visibility.Collapsed;
            QuickChevron.Glyph = expand ? "\uE70D" : "\uE76C";
        }

        private void QuickFolders_SizeChanged(object sender, SizeChangedEventArgs e) =>
            LayoutQuickFolders(e.NewSize.Width);

        private void LayoutQuickFolders(double width)
        {
            int columns = Math.Max(1, Math.Min(3, (int)(width / 200)));
            if (QuickFolders.ColumnDefinitions.Count == columns && QuickFolders.RowDefinitions.Count > 0) return;
            QuickFolders.ColumnDefinitions.Clear();
            QuickFolders.RowDefinitions.Clear();
            for (int i = 0; i < columns; ++i) QuickFolders.ColumnDefinitions.Add(new ColumnDefinition());
            for (int i = 0; i < QuickFolders.Children.Count; ++i)
            {
                if (i % columns == 0) QuickFolders.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
                if (QuickFolders.Children[i] is FrameworkElement tile)
                {
                    Grid.SetColumn(tile, i % columns);
                    Grid.SetRow(tile, i / columns);
                }
            }
        }

        private async Task OpenStartPageAsync()
        {
            string page = PreferredPage();
            int request = ++m_navigationRequestRevision;
            if (page != "Home")
            {
                try
                {
                    StorageFolder folder = await GetMountedFolderAsync(page);
                    if (request != m_navigationRequestRevision) return;
                    if (folder != null)
                    {
                        m_libraryRoots[page] = folder;
                        await OpenFolderAsync(folder, page);
                        return;
                    }
                }
                catch (Exception error)
                {
                    ShellDiagnostics.RecordException("Opening Files start page", error);
                    page = "Home";
                }
            }
            if (request != m_navigationRequestRevision) return;
            // Leave Home usable if the user cancels first-time folder authorization.
            var opening = OpenFolderAsync(ApplicationData.Current.LocalFolder, "Home");
            int homeRequest = m_navigationRequestRevision;
            await opening;
            if (page != "Home" && homeRequest == m_navigationRequestRevision)
                await OpenLibraryAsync(page);
        }

        private void CreateInitialTab()
        {
            m_switchingTabs = true;
            Muxc.TabViewItem tab = CreateTab("Home", ApplicationData.Current.LocalFolder);
            FilesTabs.SelectedItem = tab;
            ActivateTabState((FileTabState)tab.Tag);
            m_activeTab.NewTab = false;
            m_switchingTabs = false;
        }

        private Muxc.TabViewItem CreateTab(string title, StorageFolder folder)
        {
            var state = new FileTabState
            {
                CurrentFolder = folder,
                DisplayName = title,
                SelectedNavigationItem = HomeNavigationItem
            };
            var tab = new Muxc.TabViewItem
            {
                Header = title == "Home" ? ShellText.Get("Home") : title,
                // Do not parse path markup in code here. XamlBindingHelper.ConvertValue
                // is not reliable for Geometry on every UWP target (notably Xbox) and
                // fails with E_INVALIDARG while the window is being opened.
                IconSource = new Muxc.BitmapIconSource
                {
                    ShowAsMonochrome = false,
                    UriSource = new Uri("ms-appx:///Assets/Files/Windows11Icons/folders/folder.ico")
                },
                Tag = state
            };
            state.TabItem = tab;
            FilesTabs.TabItems.Add(tab);
            return tab;
        }

        private void ActivateTabState(FileTabState state)
        {
            m_activeTab = state;
            m_history = state.History;
            m_forwardHistory = state.ForwardHistory;
            m_currentFolder = state.CurrentFolder;
            m_parentLocation = state.ParentLocation;
            m_currentDisplayName = state.DisplayName;
            LocationsNavigation.SelectedItem = state.SelectedNavigationItem ?? HomeNavigationItem;
        }

        private void SaveActiveTabState()
        {
            if (m_activeTab == null) return;
            m_activeTab.CurrentFolder = m_currentFolder;
            m_activeTab.DisplayName = m_currentDisplayName;
            m_activeTab.SearchText = SearchBox?.Text ?? string.Empty;
            m_activeTab.SelectedNavigationItem = LocationsNavigation.SelectedItem;
        }

        private void FilesTabs_AddTabButtonClick(Muxc.TabView sender, object args)
        {
            Muxc.TabViewItem tab = CreateTab("Home", ApplicationData.Current.LocalFolder);
            sender.SelectedItem = tab;
        }

        private async void FilesTabs_SelectionChanged(object sender, SelectionChangedEventArgs e)
        {
            if (m_switchingTabs) return;
            bool wasShowingSettings = SettingsPage.Visibility == Visibility.Visible;
            ShowFilesSettings(false);
            Muxc.TabViewItem tab = FilesTabs.SelectedItem as Muxc.TabViewItem;
            FileTabState state = tab?.Tag as FileTabState;
            if (state == null || ReferenceEquals(state, m_activeTab)) return;

            if (!wasShowingSettings)
                SaveActiveTabState();
            ActivateTabState(state);
            if (state.NewTab)
            {
                state.NewTab = false;
                await OpenStartPageAsync();
                return;
            }
            await OpenFolderAsync(state.CurrentFolder ?? ApplicationData.Current.LocalFolder,
                string.IsNullOrWhiteSpace(state.DisplayName) ? "Home" : state.DisplayName,
                searchText: state.SearchText, parent: state.ParentLocation);
        }

        private void FilesTabs_TabCloseRequested(Muxc.TabView sender, Muxc.TabViewTabCloseRequestedEventArgs args)
        {
            CloseTab(sender, args.Tab);
        }

        private static void CloseTab(Muxc.TabView sender, Muxc.TabViewItem tab)
        {
            if (sender.TabItems.Count <= 1 || tab == null) return;

            int closedIndex = sender.TabItems.IndexOf(tab);
            bool wasSelected = ReferenceEquals(sender.SelectedItem, tab);
            sender.TabItems.Remove(tab);
            if (wasSelected && sender.TabItems.Count > 0)
                sender.SelectedIndex = Math.Max(0, Math.Min(closedIndex - 1, sender.TabItems.Count - 1));
        }

        private async void FilesWindow_KeyDown(object sender, KeyRoutedEventArgs e)
        {
            var keyboard = Window.Current.CoreWindow;
            bool control = (keyboard.GetKeyState(VirtualKey.Control) & CoreVirtualKeyStates.Down) != 0;
            bool shift = (keyboard.GetKeyState(VirtualKey.Shift) & CoreVirtualKeyStates.Down) != 0;
            bool alt = (keyboard.GetKeyState(VirtualKey.Menu) & CoreVirtualKeyStates.Down) != 0;
            if (e.Handled || alt) return;

            if (control && e.Key == VirtualKey.T)
            {
                FilesTabs.SelectedItem = CreateTab("Home", ApplicationData.Current.LocalFolder);
                e.Handled = true;
            }
            else if (control && e.Key == VirtualKey.W)
            {
                CloseTab(FilesTabs, FilesTabs.SelectedItem as Muxc.TabViewItem);
                e.Handled = true;
            }
            else if (SettingsPage.Visibility != Visibility.Visible)
            {
                var source = e.OriginalSource as DependencyObject;
                if (FindVisualAncestor<TextBox>(source) != null ||
                    FindVisualAncestor<PasswordBox>(source) != null) return;

                if (control && !shift && (e.Key == VirtualKey.X || e.Key == VirtualKey.C))
                {
                    e.Handled = true;
                    SetClipboard(null, e.Key == VirtualKey.X);
                }
                else if (control && !shift && e.Key == VirtualKey.V)
                {
                    e.Handled = true;
                    Paste_Click(null, e);
                }
                else if (!control && e.Key == VirtualKey.Delete)
                {
                    e.Handled = true;
                    if (!e.KeyStatus.WasKeyDown)
                        await DeleteEntriesAsync(GetOperationEntries(null),
                            shift ? StorageDeleteOption.PermanentDelete : StorageDeleteOption.Default);
                }
            }
        }

        public async void OpenHome()
        {
            _ = RefreshLogicalDrivesAsync();
            Visibility = Visibility.Visible;
            ShowFilesSettings(false);
            AppState.Instance.SetFilesWindowState(true, false);
            AppState.Instance.ActivateFiles();
            m_history.Clear();
            m_forwardHistory.Clear();
            LocationsNavigation.SelectedItem = HomeNavigationItem;
            await OpenStartPageAsync();
        }

        public void Restore()
        {
            _ = RefreshLogicalDrivesAsync();
            Visibility = Visibility.Visible;
            AppState.Instance.SetFilesWindowState(true, false);
            AppState.Instance.ActivateFiles();
            if (m_refreshFolderOnRestore && SettingsPage.Visibility != Visibility.Visible && m_currentFolder != null)
                _ = OpenFolderAsync(m_currentFolder, m_currentDisplayName, reportErrors: false, preserveSearch: true);
        }

        public void OpenDownloadedFile(string filePath) => OpenFolderAndSelect(filePath, true);

        public async void OpenFolderAndSelect(string filePath, bool openFile = false)
        {
            if (string.IsNullOrWhiteSpace(filePath)) return;

            if (!openFile)
            {
                Visibility = Visibility.Visible;
                ShowFilesSettings(false);
                AppState.Instance.SetFilesWindowState(true, false);
                AppState.Instance.ActivateFiles();
            }

            int request = openFile ? 0 : ++m_navigationRequestRevision;
            StorageFile file;
            StorageFolder folder;
            try
            {
                file = await StorageFile.GetFileFromPathAsync(filePath);
                folder = await file.GetParentAsync();
            }
            catch
            {
                try
                {
                    const string downloadToken = "Gecko.Downloads.v1";
                    var access = StorageApplicationPermissions.FutureAccessList;
                    if (!access.ContainsItem(downloadToken)) return;
                    folder = await access.GetFolderAsync(downloadToken);
                    if (!string.Equals(System.IO.Path.GetDirectoryName(filePath), folder.Path, StringComparison.OrdinalIgnoreCase)) return;
                    file = await folder.GetFileAsync(System.IO.Path.GetFileName(filePath));
                }
                catch { return; }
            }

            try
            {
                if (openFile) await OpenFileAsync(file, folder);
                else
                {
                    if (request != m_navigationRequestRevision) return;
                    int expectedRequest = request + 1;
                    await OpenFolderAsync(folder, folder.DisplayName, true);
                    if (expectedRequest == m_navigationRequestRevision)
                        SelectFile(file.Path, file.Name);
                }
            }
            catch { }
        }

        private void SelectFile(string path, string name)
        {
            FileEntry entry = m_items.FirstOrDefault(item => !item.IsDirectory &&
                ((!string.IsNullOrEmpty(path) && string.Equals(item.Path, path, StringComparison.OrdinalIgnoreCase)) ||
                 string.Equals(item.Name, name, StringComparison.OrdinalIgnoreCase)));
            if (entry == null) return;
            ItemsList.SelectedItems.Clear();
            ItemsList.SelectedItem = entry;
            ItemsList.ScrollIntoView(entry);
            ItemsList.Focus(FocusState.Programmatic);
        }

        public void CloseFromTaskView() => Close_Click(this, null);

        private void Close_Click(object sender, RoutedEventArgs e)
        {
            ++m_navigationRequestRevision;
            Visibility = Visibility.Collapsed;
            AppState.Instance.SetFilesWindowState(false, false);
        }
        private void Minimize_Click(object sender, RoutedEventArgs e)
        {
            Visibility = Visibility.Collapsed;
            AppState.Instance.SetFilesWindowState(true, true);
        }
        private void Maximize_Click(object sender, RoutedEventArgs e)
        {
            Canvas host = VisualTreeHelper.GetParent(this) as Canvas;
            if (host == null) return;
            if (!m_maximized)
            {
                m_restoreLeft = Canvas.GetLeft(this); m_restoreTop = Canvas.GetTop(this);
                m_restoreWidth = Width; m_restoreHeight = Height;
                Canvas.SetLeft(this, 0); Canvas.SetTop(this, 0);
                Width = host.ActualWidth; Height = host.ActualHeight;
                m_maximized = true;
            }
            else
            {
                Canvas.SetLeft(this, m_restoreLeft); Canvas.SetTop(this, m_restoreTop);
                Width = m_restoreWidth; Height = m_restoreHeight;
                m_maximized = false;
            }
        }

        private void ContextFlyout_Opened(object sender, object e) => MainPage.SetPopupCursorVisibility(true);
        private void ContextFlyout_Closed(object sender, object e)
        {
            MainPage.SetPopupCursorVisibility(false);
        }

        private void ItemsList_RightTapped(object sender, RightTappedRoutedEventArgs e)
        {
            ListView list = sender as ListView;
            if (list == null)
                return;

            FileEntry entry = GetRowEntry(e.OriginalSource as DependencyObject);

            MenuFlyout flyout;
            if (entry != null)
            {
                // Right-clicking an unselected row makes that row the sole target.
                // Right-clicking one of several selected rows preserves the group.
                if (!list.SelectedItems.Contains(entry))
                {
                    list.SelectedItems.Clear();
                    list.SelectedItem = entry;
                }

                flyout = list.Resources["ItemContextMenu"] as MenuFlyout;
                var selection = list.SelectedItems.OfType<FileEntry>().ToList();
                if (!selection.Contains(entry)) selection = new List<FileEntry> { entry };
                if (flyout != null) SetMenuSelection(flyout.Items, new MenuSelection(entry, selection));
                var wineAction = flyout?.Items.OfType<MenuFlyoutItem>()
                    .FirstOrDefault(item => item.Name == "OpenWithWineItem");
                if (wineAction != null)
                    wineAction.Visibility = string.Equals(entry.Extension, ".exe", StringComparison.OrdinalIgnoreCase)
                        ? Visibility.Visible
                        : Visibility.Collapsed;
                MenuFlyoutSubItem archiveMenu = flyout?.Items
                    .OfType<MenuFlyoutSubItem>()
                    .FirstOrDefault(item => string.Equals(item.Tag as string, "ArchiveActions", StringComparison.Ordinal));
                if (archiveMenu != null)
                {
                    archiveMenu.Visibility = selection.All(x => x.IsArchive) ? Visibility.Visible : Visibility.Collapsed;
                    foreach (var action in archiveMenu.Items.OfType<MenuFlyoutItem>())
                    {
                        if (action.Name == "ExtractNamedItem")
                            action.Text = selection.Count > 1 ? ShellText.Get("Extract each to a separate folder")
                                : ShellText.Format("Extract to {0}", ArchiveFolderName(entry.Name) + "\\");
                        if (action.Name == "ExtractOpenItem")
                            action.Visibility = selection.Count == 1 ? Visibility.Visible : Visibility.Collapsed;
                    }
                }
            }
            else
            {
                // A background click is never allowed to inherit a previous target.
                list.SelectedItems.Clear();
                flyout = list.Resources["BackgroundContextMenu"] as MenuFlyout;
            }

            flyout?.ShowAt(list, e.GetPosition(list));
            e.Handled = true;
        }

        private FileEntry GetRowEntry(DependencyObject source)
        {
            var container = FindVisualAncestor<ListViewItem>(source);
            int index = container == null ? -1 : ItemsList.IndexFromContainer(container);
            return index >= 0 && index < ItemsList.Items.Count ? ItemsList.Items[index] as FileEntry : null;
        }

        private static void SetMenuSelection(IEnumerable<MenuFlyoutItemBase> items, MenuSelection selection)
        {
            foreach (var item in items)
            {
                if (item is MenuFlyoutSubItem submenu)
                    SetMenuSelection(submenu.Items, selection);
                else if (item is MenuFlyoutItem action)
                    action.Tag = selection;
            }
        }

        private sealed class MenuSelection
        {
            public MenuSelection(FileEntry target, IReadOnlyList<FileEntry> entries)
            {
                Target = target;
                Entries = entries;
            }

            public FileEntry Target { get; }
            public IReadOnlyList<FileEntry> Entries { get; }
        }

        private static T FindVisualAncestor<T>(DependencyObject source) where T : DependencyObject
        {
            DependencyObject current = source;
            while (current != null)
            {
                if (current is T match)
                    return match;
                current = VisualTreeHelper.GetParent(current);
            }

            return null;
        }

        private void TitleBar_PointerPressed(object sender, PointerRoutedEventArgs e)
        {
            if (m_maximized) return;
            m_dragging = true; m_startPoint = e.GetCurrentPoint(VisualTreeHelper.GetParent(this) as UIElement).Position;
            m_startLeft = Canvas.GetLeft(this); m_startTop = Canvas.GetTop(this);
            m_dragSurface = sender as UIElement;
            m_dragSurface?.CapturePointer(e.Pointer);
        }
        private void TitleBar_PointerMoved(object sender, PointerRoutedEventArgs e)
        {
            if (!m_dragging) return;
            Point point = e.GetCurrentPoint(VisualTreeHelper.GetParent(this) as UIElement).Position;
            Canvas.SetLeft(this, Math.Max(0, m_startLeft + point.X - m_startPoint.X));
            Canvas.SetTop(this, Math.Max(0, m_startTop + point.Y - m_startPoint.Y));
        }
        private void TitleBar_PointerReleased(object sender, PointerRoutedEventArgs e)
        {
            m_dragging = false;
            m_dragSurface?.ReleasePointerCaptures();
            m_dragSurface = null;
        }
        private void TitleBar_DoubleTapped(object sender, DoubleTappedRoutedEventArgs e)
        {
            e.Handled = true;
            m_dragging = false;
            m_dragSurface?.ReleasePointerCaptures();
            m_dragSurface = null;
            Maximize_Click(sender, null);
        }
        private void ResizeGrip_PointerPressed(object sender, PointerRoutedEventArgs e)
        {
            if (m_maximized) return;
            if (m_resizing || !WindowResize.TryCapture(sender, e)) return;
            AppState.Instance.ActivateFiles();
            m_resizing = true;
            m_resizeCorner = WindowResize.CornerFromTag((sender as FrameworkElement)?.Tag);
            m_startPoint = e.GetCurrentPoint(WindowResize.CoordinateSpace(this)).Position;
            m_startLeft = Canvas.GetLeft(this); m_startTop = Canvas.GetTop(this);
            m_startWidth = Width; m_startHeight = Height;
            e.Handled = true;
        }
        private void ResizeGrip_PointerMoved(object sender, PointerRoutedEventArgs e)
        {
            if (!m_resizing) return;
            Rect bounds = WindowResize.Calculate(m_resizeCorner, m_startPoint,
                e.GetCurrentPoint(WindowResize.CoordinateSpace(this)).Position,
                new Rect(m_startLeft, m_startTop, m_startWidth, m_startHeight), 480, 320);
            Canvas.SetLeft(this, bounds.X); Canvas.SetTop(this, bounds.Y);
            Width = bounds.Width; Height = bounds.Height;
        }
        private void ResizeGrip_PointerReleased(object sender, PointerRoutedEventArgs e) { m_resizing = false; (sender as UIElement)?.ReleasePointerCaptures(); }
        private async void Home_Click(object sender, RoutedEventArgs e)
        {
            ShowFilesSettings(false);
            m_history.Clear();
            m_forwardHistory.Clear();
            LocationsNavigation.SelectedItem = HomeNavigationItem;
            if (m_activeTab != null)
                m_activeTab.SelectedNavigationItem = HomeNavigationItem;
            await OpenFolderAsync(ApplicationData.Current.LocalFolder, "Home", false);
        }

        private async void Library_Click(object sender, RoutedEventArgs e)
        {
            string location = (sender as FrameworkElement)?.Tag as string;
            await OpenLibraryAsync(location);
        }

        private async void LocationsNavigation_ItemInvoked(NavigationView sender, NavigationViewItemInvokedEventArgs e)
        {
            if (e.IsSettingsInvoked)
            {
                ++m_navigationRequestRevision;
                ShowFilesSettings(true);
                return;
            }

            ShowFilesSettings(false);
            NavigationViewItem selectedItem = e.InvokedItemContainer as NavigationViewItem;
            string location = selectedItem?.Tag as string;
            if (m_activeTab != null)
                m_activeTab.SelectedNavigationItem = selectedItem;
            if (location == "Home")
            {
                m_history.Clear();
                m_forwardHistory.Clear();
                await OpenFolderAsync(ApplicationData.Current.LocalFolder, "Home", false);
                return;
            }
            if (selectedItem != null && m_logicalDriveItems.Contains(selectedItem))
                await OpenLogicalDriveAsync(location);
            else
                await OpenLibraryAsync(location);
        }

        private async void ResetAuthorizedFolders_Click(object sender, RoutedEventArgs e)
        {
            var accessList = StorageApplicationPermissions.FutureAccessList;
            List<string> filesTokens = accessList.Entries
                .Where(entry => entry.Token.StartsWith(MountPrefix, StringComparison.Ordinal))
                .Select(entry => entry.Token)
                .ToList();

            foreach (string token in filesTokens)
                accessList.Remove(token);

            ApplicationData.Current.LocalSettings.Values.Remove(RemovableMediaNameKey);
            m_libraryRoots.Clear();
            RemovableMediaItem.Content = ShellText.Get("Removable media");
            m_clipboardEntries.Clear();
            m_clipboardRevision++;
            m_cutOperation = false;
            UpdateStatus();

            foreach (Muxc.TabViewItem tab in FilesTabs.TabItems.OfType<Muxc.TabViewItem>())
            {
                FileTabState state = tab.Tag as FileTabState;
                if (state == null) continue;

                state.CurrentFolder = ApplicationData.Current.LocalFolder;
                state.ParentLocation = null;
                state.DisplayName = "Home";
                state.SearchText = string.Empty;
                state.SelectedNavigationItem = HomeNavigationItem;
                state.History.Clear();
                state.ForwardHistory.Clear();
                tab.Header = ShellText.Get("Home");
            }

            m_currentFolder = ApplicationData.Current.LocalFolder;
            m_currentDisplayName = "Home";
            m_history.Clear();
            m_forwardHistory.Clear();
            LocationsNavigation.SelectedItem = HomeNavigationItem;
            if (m_activeTab != null) m_activeTab.SelectedNavigationItem = HomeNavigationItem;
            await OpenFolderAsync(ApplicationData.Current.LocalFolder, "Home", false);

            ResetAuthorizedFoldersStatus.Text = filesTokens.Count == 0
                ? "There were no authorized folders to reset."
                : filesTokens.Count == 1
                    ? "1 authorized folder was reset."
                    : filesTokens.Count + " authorized folders were reset.";
            ResetAuthorizedFoldersStatus.Visibility = Visibility.Visible;
        }

        private void ToggleDrives_Click(object sender, RoutedEventArgs e)
        {
            bool expand = DriveTiles.Visibility != Visibility.Visible;
            DriveTiles.Visibility = expand ? Visibility.Visible : Visibility.Collapsed;
            DriveChevron.Glyph = expand ? "\uE70D" : "\uE76C";
        }

        private void DriveTiles_SizeChanged(object sender, SizeChangedEventArgs e) => LayoutDrives();

        private void LayoutDrives()
        {
            int count = DriveTiles.Children.Count;
            if (count == 0) return;
            int columns = Math.Max(1, Math.Min(count, (int)(DriveTiles.ActualWidth / 254)));
            DriveTiles.ColumnDefinitions.Clear();
            DriveTiles.RowDefinitions.Clear();
            for (int i = 0; i < columns; i++)
                DriveTiles.ColumnDefinitions.Add(new ColumnDefinition { MaxWidth = 254 });
            for (int i = 0; i < count; i++)
            {
                if (i % columns == 0) DriveTiles.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
                Grid.SetColumn((FrameworkElement)DriveTiles.Children[i], i % columns);
                Grid.SetRow((FrameworkElement)DriveTiles.Children[i], i / columns);
            }
        }

        private static string DriveSize(ulong bytes)
        {
            double size = bytes;
            int unit = 0;
            while (size >= 1024 && unit < FileSizeUnits.Length - 1) { size /= 1024; unit++; }
            return size.ToString(unit == 0 || size >= 100 ? "0" : size >= 10 ? "0.0" : "0.00",
                ShellText.FormattingCulture) + " " + FileSizeUnits[unit];
        }

        private async Task<Button> CreateDriveTileAsync(StorageFolder folder, string root)
        {
            string letter = root.TrimEnd('\\');
            string label = folder.DisplayName;
            if (string.IsNullOrWhiteSpace(label) || label == root || label == letter) label = ShellText.Get("Removable media");
            if (label.IndexOf(letter, StringComparison.OrdinalIgnoreCase) < 0) label += " (" + letter + ")";
            var grid = new Grid { ColumnSpacing = 6 };
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(48) });
            grid.ColumnDefinitions.Add(new ColumnDefinition());
            var icon = new Image { Width = 48, Height = 48, Stretch = Stretch.Uniform,
                Source = new BitmapImage(new Uri("ms-appx:///Assets/Files/FluentIcons/SidebarSections/Drives.png")) };
            grid.Children.Add(icon);
            var info = new StackPanel { VerticalAlignment = VerticalAlignment.Center, Spacing = 2 };
            Grid.SetColumn(info, 1);
            grid.Children.Add(info);
            info.Children.Add(new TextBlock { Text = label, FontSize = 12, TextTrimming = TextTrimming.CharacterEllipsis });
            try
            {
                var props = await folder.Properties.RetrievePropertiesAsync(new[] { "System.Capacity", "System.FreeSpace" });
                if (props.TryGetValue("System.Capacity", out var c) && c != null &&
                    props.TryGetValue("System.FreeSpace", out var f) && f != null)
                {
                    ulong total = Convert.ToUInt64(c), free = Convert.ToUInt64(f);
                    if (total > 0 && free <= total)
                    {
                        double ratio = (double)free / total;
                        var track = new Grid { Background = new SolidColorBrush(Windows.UI.Color.FromArgb(255,230,230,230)) };
                        track.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1 - ratio, GridUnitType.Star) });
                        track.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(ratio, GridUnitType.Star) });
                        track.Children.Add(new Border { Background = new SolidColorBrush(ratio < .1 ?
                            Windows.UI.Color.FromArgb(255,190,45,25) : Windows.UI.Color.FromArgb(255,0,120,215)) });
                        info.Children.Add(new Border { Height = 14, BorderThickness = new Thickness(1),
                            BorderBrush = new SolidColorBrush(Windows.UI.Colors.Silver), Child = track });
                        info.Children.Add(new TextBlock { FontSize = 12, TextTrimming = TextTrimming.CharacterEllipsis,
                            Text = ShellText.Format("{0} free of {1}", DriveSize(free), DriveSize(total)) });
                    }
                }
            }
            catch (Exception ex) { ShellDiagnostics.WriteDebug("Drive capacity " + ex.HResult); }
            var tile = new Button { Content = grid, HorizontalAlignment = HorizontalAlignment.Stretch,
                HorizontalContentAlignment = HorizontalAlignment.Stretch, Background = new SolidColorBrush(Windows.UI.Colors.Transparent),
                BorderThickness = new Thickness(0), Padding = new Thickness(10, 3, 5, 3), MinHeight = 56, Margin = new Thickness(0,0,3,2) };
            tile.Click += async (sender, args) =>
            {
                var item = m_logicalDriveItems.FirstOrDefault(d => string.Equals(d.Tag as string, root, StringComparison.OrdinalIgnoreCase));
                LocationsNavigation.SelectedItem = item ?? RemovableMediaItem;
                if (m_activeTab != null) m_activeTab.SelectedNavigationItem = LocationsNavigation.SelectedItem;
                await OpenFolderAsync(folder, letter, true);
            };
            return tile;
        }

        private async Task RefreshHomeDrivesAsync(Dictionary<string, StorageFolder> drives)
        {
            try
            {
                foreach (var device in await KnownFolders.RemovableDevices.GetFoldersAsync())
                    if (!string.IsNullOrEmpty(device.Path)) drives[device.Path] = device;
            }
            catch (Exception ex) { ShellDiagnostics.WriteDebug("Removable devices " + ex.HResult); }
            var mounted = await GetMountedFolderAsync("Removable media");
            if (mounted != null && !string.IsNullOrEmpty(mounted.Path) &&
                string.Equals(mounted.Path, System.IO.Path.GetPathRoot(mounted.Path), StringComparison.OrdinalIgnoreCase))
                drives[mounted.Path] = mounted;
            var tiles = new List<Button>();
            foreach (var pair in drives.OrderBy(d => d.Key))
            {
                try
                {
                    await pair.Value.GetItemsAsync(0, 1);
                    tiles.Add(await CreateDriveTileAsync(pair.Value, pair.Key));
                }
                catch (Exception error) when (IsDriveAccessError(error)) { }
            }
            DriveTiles.Children.Clear();
            foreach (var tile in tiles) DriveTiles.Children.Add(tile);
            DriveSection.Visibility = tiles.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
            LayoutDrives();
        }

        private async Task RefreshLogicalDrivesAsync()
        {
            if (m_loadingLogicalDrives) return;
            m_loadingLogicalDrives = true;
            try
            {
                var candidates = await Task.Run(NativeFolderListing.ReadDriveRoots);
                var roots = new List<string>();
                var external = new Dictionary<string, StorageFolder>(StringComparer.OrdinalIgnoreCase);
                foreach (string root in candidates)
                {
                    try
                    {
                        var folder = await ResolveLogicalDriveAsync(root);
                        // A volume can resolve but deny enumeration. Empty drives are valid.
                        await folder.GetItemsAsync(0, 1);
                        roots.Add(root);
                        if (NativeFolderListing.IsRemovable(root)) external[root] = folder;
                    }
                    catch (Exception error) when (IsDriveAccessError(error))
                    {
                        // Skip inaccessible or disconnected volumes independently.
                    }
                }
                await RefreshHomeDrivesAsync(external);
                if (m_logicalDriveItems.Select(item => item.Tag as string).SequenceEqual(roots)) return;
                var items = LocationsNavigation.MenuItems;
                foreach (var item in m_logicalDriveItems) items.Remove(item);
                m_logicalDriveItems.Clear();

                foreach (string root in roots)
                {
                    var item = new NavigationViewItem
                    {
                        Content = root.TrimEnd(System.IO.Path.DirectorySeparatorChar),
                        Tag = root,
                        Icon = new FontIcon { Glyph = "\uEDA2" }
                    };
                    items.Add(item);
                    m_logicalDriveItems.Add(item);
                }
            }
            catch (Exception error)
            {
                ShellDiagnostics.RecordException("Listing logical drives in Files", error);
            }
            finally { m_loadingLogicalDrives = false; }
        }

        private static bool IsDriveAccessError(Exception error) =>
            error is UnauthorizedAccessException || error is System.IO.IOException ||
            error is System.Runtime.InteropServices.COMException || error is ArgumentException;

        private async Task<StorageFolder> ResolveLogicalDriveAsync(string root)
        {
            var mounted = await GetMountedFolderAsync(root);
            return mounted ?? await StorageFolder.GetFolderFromPathAsync(root);
        }

        private async Task OpenLogicalDriveAsync(string root)
        {
            int request = ++m_navigationRequestRevision;
            StorageFolder folder;
            try { folder = await ResolveLogicalDriveAsync(root); }
            catch (Exception error) when (IsDriveAccessError(error)) { folder = null; }

            if (request != m_navigationRequestRevision) return;
            if (folder == null)
                await OpenLibraryAsync(root);
            else
                await OpenFolderAsync(folder, root.TrimEnd(System.IO.Path.DirectorySeparatorChar), true);
        }


        private async Task OpenLibraryAsync(string location)
        {
            if (string.IsNullOrWhiteSpace(location)) return;

            int request = ++m_navigationRequestRevision;
            StorageFolder folder = await GetMountedFolderAsync(location);
            if (request != m_navigationRequestRevision) return;
            if (folder == null)
            {
                string locationLabel = ShellText.Get(location);
                string pickerInstructions = location == "Removable media"
                    ? ShellText.Get("Choose the root of the removable drive. CoreShell will show its drive letter and label here.")
                    : ShellText.Format("To use {0}, choose the folder you want CoreShell Files to access. This permission is saved for future use.", locationLabel);
                var dialog = new ContentDialog
                {
                    Title = ShellText.Format("Choose {0}", locationLabel),
                    Content = pickerInstructions,
                    PrimaryButtonText = ShellText.Get("Choose folder"),
                    CloseButtonText = ShellText.Get("Cancel")
                };
                if (await dialog.ShowAsync() != ContentDialogResult.Primary ||
                    request != m_navigationRequestRevision) return;

                PickerLocationId start;
                switch (location)
                {
                    case "Downloads": start = PickerLocationId.Downloads; break;
                    case "Documents": start = PickerLocationId.DocumentsLibrary; break;
                    case "Pictures": start = PickerLocationId.PicturesLibrary; break;
                    case "Music": start = PickerLocationId.MusicLibrary; break;
                    case "Videos": start = PickerLocationId.VideosLibrary; break;
                    default: start = PickerLocationId.ComputerFolder; break;
                }
                var picker = new FolderPicker
                {
                    SuggestedStartLocation = start,
                    SettingsIdentifier = "FilesMount" + start
                };
                picker.FileTypeFilter.Add("*");
                folder = await picker.PickSingleFolderAsync();
                if (folder == null || request != m_navigationRequestRevision) return;
                StorageApplicationPermissions.FutureAccessList.AddOrReplace(MountPrefix + location, folder);
                if (location == "Removable media") SaveRemovableMediaName(folder);
            }
            if (StartPages.Contains(location)) m_libraryRoots[location] = folder;
            await OpenFolderAsync(folder, GetLocationDisplayName(location, folder), true);
        }

        private async Task<StorageFolder> GetMountedFolderAsync(string location)
        {
            if (location == DesktopItems.FolderName) return await DesktopItems.GetFolderAsync();
            string token = MountPrefix + location;
            if (!StorageApplicationPermissions.FutureAccessList.ContainsItem(token)) return null;
            try { return await StorageApplicationPermissions.FutureAccessList.GetFolderAsync(token); }
            catch (Exception error)
            {
                // Temporary device removal must not erase the saved permission.
                ShellDiagnostics.RecordException("Resolving authorized Files folder", error);
                return null;
            }
        }

        private async Task OpenFolderAsync(StorageFolder folder, string displayName, bool addToHistory = false, bool reportErrors = true, bool preserveSearch = false, string searchText = null, FolderLocation parent = null)
        {
            if (folder == null) return;
            m_refreshFolderOnRestore = false;
            if (!preserveSearch) ++m_navigationRequestRevision;
            FileTabState targetTab = m_activeTab;
            int loadRevision = ++m_folderLoadRevision;
            if (addToHistory && m_currentFolder != null)
            {
                m_history.Push(CaptureFolderLocation());
                m_forwardHistory.Clear();
            }
            m_currentFolder = folder;
            if (!preserveSearch) m_parentLocation = parent;
            bool home = displayName == "Home" && folder.IsEqual(ApplicationData.Current.LocalFolder);
            bool library = m_libraryRoots.TryGetValue(displayName ?? "", out var rootFolder) && folder.IsEqual(rootFolder);
            string caption = home || library ? ShellText.Get(displayName) : displayName;
            m_currentDisplayName = displayName;
            if (m_activeTab != null)
            {
                m_activeTab.CurrentFolder = folder;
                m_activeTab.ParentLocation = m_parentLocation;
                m_activeTab.DisplayName = displayName;
                if (m_activeTab.TabItem != null)
                    m_activeTab.TabItem.Header = caption;
            }
            if (home) _ = RefreshLogicalDrivesAsync();
            HomeHeader.Visibility = home ? Visibility.Visible : Visibility.Collapsed;
            ColumnHeaders.Visibility = home || m_viewMode != "Details" ? Visibility.Collapsed : Visibility.Visible;
            if (home || library)
            {
                var item = LocationsNavigation.MenuItems.OfType<NavigationViewItem>()
                    .FirstOrDefault(entry => entry.Tag as string == displayName);
                if (item != null)
                {
                    LocationsNavigation.SelectedItem = item;
                    if (m_activeTab != null) m_activeTab.SelectedNavigationItem = item;
                }
            }
            if (targetTab?.TabItem?.IconSource is Muxc.BitmapIconSource icon)
                icon.UriSource = FolderIcon(home || library ? displayName : "folder");
            AddressIcon.Glyph = home ? "\uE80F" : "\uE770";
            SearchBox.PlaceholderText = ShellText.Format("Search {0}", caption);
            PathText.Text = caption;
            bool canGoBack = m_history.Count > 0;
            bool canGoForward = m_forwardHistory.Count > 0;
            bool canGoUp = m_parentLocation != null;
            var focused = FocusManager.GetFocusedElement();
            if ((!canGoBack && ReferenceEquals(focused, BackButton)) ||
                (!canGoForward && ReferenceEquals(focused, ForwardButton)) ||
                (!canGoUp && ReferenceEquals(focused, UpButton)))
                RefreshButton.Focus(FocusState.Programmatic);

            BackButton.IsEnabled = canGoBack;
            ForwardButton.IsEnabled = canGoForward;
            UpButton.IsEnabled = canGoUp;
            if (!preserveSearch)
            {
                m_allItems = Array.Empty<FileEntry>();
                PublishItems(m_allItems);
                SearchBox.Text = searchText ?? string.Empty;
            }
            try
            {
                string path = folder.Path;
                var nativeItems = await Task.Run(() => NativeFolderListing.TryRead(path)?
                    .OrderBy(item => !item.IsDirectory)
                    .ThenBy(item => item.Name, StringComparer.Create(ShellText.FormattingCulture, true)).ToList());
                if (loadRevision != m_folderLoadRevision || !ReferenceEquals(targetTab, m_activeTab)) return;
                var loadedItems = nativeItems != null
                    ? nativeItems.Select(item => CreateNativeFileEntry(folder, item)).ToList()
                    : await ReadBrokeredFolderAsync(folder, loadRevision);

                // A slower storage provider must not overwrite the contents after the
                // user has already changed to another tab or navigated somewhere else.
                if (loadRevision != m_folderLoadRevision || !ReferenceEquals(targetTab, m_activeTab)) return;
                var selectedNames = preserveSearch
                    ? new HashSet<string>(ItemsList.SelectedItems.OfType<FileEntry>().Select(item => item.Name), StringComparer.Ordinal)
                    : null;
                m_allItems = loadedItems;
                ApplyFilter();
                if (selectedNames != null)
                {
                    foreach (var item in m_items)
                        if (selectedNames.Contains(item.Name)) ItemsList.SelectedItems.Add(item);
                }
            }
            catch (Exception)
            {
                if (loadRevision != m_folderLoadRevision || !ReferenceEquals(targetTab, m_activeTab)) return;
                if (!reportErrors)
                {
                    StatusText.Text = ShellText.Get("This folder changed during the operation. Refresh or choose another folder.");
                    return;
                }
                await new ContentDialog
                {
                    Title = ShellText.Get("Folder unavailable"),
                    Content = ShellText.Get("CoreShell no longer has access to this folder. Choose it again from the sidebar."),
                    CloseButtonText = "OK"
                }.ShowAsync();
            }
        }

        private ImageSource GetListingIcon(bool directory, string extension)
        {
            string uri = !directory && IsPackageExtension(extension)
                ? "ms-appx:///Assets/Files/FluentIcons/Package.png"
                : "ms-appx:///Assets/Files/Windows11Icons/" +
                    (directory ? "folders/folder.ico" : GetExtensionIconPath(extension));
            if (!m_listingIcons.TryGetValue(uri, out var icon))
            {
                icon = new BitmapImage(new Uri(uri));
                m_listingIcons.Add(uri, icon);
            }
            return icon;
        }

        private FileEntry CreateNativeFileEntry(StorageFolder parent, NativeFolderListing.Entry item)
        {
            string extension = System.IO.Path.GetExtension(item.Name);
            return new FileEntry
            {
                Parent = parent,
                Name = item.Name,
                Directory = item.IsDirectory,
                Kind = item.IsDirectory ? ShellText.Get("Folder") : string.IsNullOrEmpty(extension)
                    ? ShellText.Get("File") : ShellText.Format("{0} file", extension.Substring(1).ToUpperInvariant()),
                SizeText = item.IsDirectory ? string.Empty : FormatSize(item.Size),
                DateModifiedText = FormatDate(item.DateModified),
                FallbackIcon = GetListingIcon(item.IsDirectory, extension)
            };
        }

        private static bool IsPackageExtension(string extension)
        {
            switch (extension?.ToLowerInvariant())
            {
                case ".appx": case ".appxbundle": case ".msix": case ".msixbundle": return true;
                default: return false;
            }
        }

        private async Task<List<FileEntry>> ReadBrokeredFolderAsync(StorageFolder folder, int loadRevision)
        {
            var folders = await folder.GetFoldersAsync();
            var loadedItems = new List<FileEntry>(folders.Count);
            if (loadRevision != m_folderLoadRevision) return loadedItems;

            foreach (StorageFolder child in folders)
                loadedItems.Add(new FileEntry
                {
                    Name = child.Name,
                    Kind = "Folder",
                    FallbackIcon = GetListingIcon(true, null),
                    Folder = child,
                    Parent = folder,
                    DateModifiedText = FormatDate(child.DateCreated)
                });
            foreach (StorageFile child in await folder.GetFilesAsync())
            {
                if (loadRevision != m_folderLoadRevision) break;
                BasicProperties properties = null;
                try { properties = await child.GetBasicPropertiesAsync(); }
                catch (Exception error) { ShellDiagnostics.RecordException("Reading Files item metadata", error); }
                if (loadRevision != m_folderLoadRevision) break;
                var entry = new FileEntry
                {
                    Name = child.Name,
                    Kind = string.IsNullOrWhiteSpace(child.DisplayType) ? child.FileType : child.DisplayType,
                    SizeText = properties == null ? string.Empty : FormatSize(properties.Size),
                    DateModifiedText = properties == null ? string.Empty : FormatDate(properties.DateModified),
                    FallbackIcon = GetListingIcon(false, child.FileType),
                    File = child,
                    Parent = folder
                };
                loadedItems.Add(entry);
            }

            return loadedItems.OrderBy(item => !item.IsDirectory)
                .ThenBy(item => item.Name, StringComparer.Create(ShellText.FormattingCulture, true)).ToList();
        }

        private async void ItemsList_DoubleTapped(object sender, DoubleTappedRoutedEventArgs e)
        {
            FileEntry entry = GetRowEntry(e.OriginalSource as DependencyObject);
            if (entry == null) return;
            e.Handled = true;
            await OpenEntryAsync(entry);
        }

        private async void ItemsList_KeyDown(object sender, KeyRoutedEventArgs e)
        {
            if (e.Key != VirtualKey.Enter) return;
            e.Handled = true;
            await OpenEntryAsync(ItemsList.SelectedItem as FileEntry);
        }

        private async Task OpenEntryAsync(FileEntry entry)
        {
            if (entry == null) return;
            var parent = entry.Parent ?? m_currentFolder;
            int request = ++m_navigationRequestRevision;
            try
            {
                var item = await entry.ResolveAsync();
                if (request != m_navigationRequestRevision) return;
                if (item is StorageFolder folder)
                    await OpenFolderAsync(folder, entry.Name, true, parent: CaptureFolderLocation());
                else if (item is StorageFile file) await OpenFileAsync(file, parent);
                else await ShowOperationErrorAsync(ShellText.Get("This item is no longer available."));
            }
            catch (Exception error)
            {
                ShellDiagnostics.RecordException("Opening Files entry", error);
                if (request == m_navigationRequestRevision)
                    await ShowOperationErrorAsync(ShellText.Get("Files could not open this item."));
            }
        }

        private async void OpenWithWine_Click(object sender, RoutedEventArgs e)
        {
            var entry = GetEntry(sender);
            if (!string.Equals(entry?.Extension, ".exe", StringComparison.OrdinalIgnoreCase)) return;

            try
            {
                if (await entry.ResolveAsync() is StorageFile executable)
                    App.ServiceProvider.GetRequiredService<IWindowManagerService>().OpenWithWine(executable);
                else
                    await ShowOperationErrorAsync(ShellText.Get("This executable is no longer available."));
            }
            catch (Exception error)
            {
                ShellDiagnostics.RecordException("Opening executable with Wine", error);
                await ShowOperationErrorAsync(ShellText.Get("Files could not open this executable with Wine."));
            }
        }

        internal async Task OpenDesktopFolderAsync(StorageFolder folder = null)
        {
            int request = ++m_navigationRequestRevision;
            var desktop = await DesktopItems.GetFolderAsync();
            if (request != m_navigationRequestRevision) return;
            folder = folder ?? desktop;
            m_libraryRoots[DesktopItems.FolderName] = desktop;
            ShowFilesSettings(false);
            Restore();
            LocationsNavigation.SelectedItem = DesktopNavigationItem;
            if (m_activeTab != null) m_activeTab.SelectedNavigationItem = DesktopNavigationItem;
            bool isDesktop = folder.IsEqual(desktop);
            var parent = !isDesktop && FileTransferService.IsDescendant(folder.Path, desktop.Path)
                ? new FolderLocation { Folder = desktop, DisplayName = DesktopItems.FolderName }
                : null;
            await OpenFolderAsync(folder, isDesktop ? DesktopItems.FolderName : folder.DisplayName, true, parent: parent);
        }

        internal async Task OpenFileAsync(StorageFile file, StorageFolder folder)
        {
            if (DesktopItems.IsShortcut(file))
            {
                if (!await DesktopItems.OpenShortcutAsync(file))
                    await ShowOperationErrorAsync(ShellText.Get("The app for this shortcut is unavailable"));
            }
            else if (AppPackageService.IsPackage(file))
                await Dispatcher.RunAsync(CoreDispatcherPriority.Normal, () => AppInstallerWindow.RequestOpen(file));
            else if (string.Equals(file.FileType, ".exe", StringComparison.OrdinalIgnoreCase))
            {
                // Executables always use the packaged Windows icon. Do not ask
                // the storage provider for an executable thumbnail.
                Win32WindowManagerService.Instance.Open(file, folder);
            }
            else if (string.Equals(file.FileType, ".txt", StringComparison.OrdinalIgnoreCase))
                AppState.Instance.RequestNotepadOpen(file);
            else if (string.Equals(file.FileType, ".pdf", StringComparison.OrdinalIgnoreCase))
                AppState.Instance.RequestFirefoxOpen(file);
            else if (ArchiveService.IsArchive(file))
                await OpenArchivePreviewAsync(file);
            else if (!await Launcher.LaunchFileAsync(file))
            {
                await ShowOperationErrorAsync(ShellText.Get("No app could open this file."));
                return;
            }
            if (!DesktopItems.IsShortcut(file))
                factoryos_10x_shell.Views.StartMenu.RememberFile(file);
        }

        private async void Back_Click(object sender, RoutedEventArgs e)
        {
            if (m_history.Count == 0) return;
            if (m_currentFolder != null)
                m_forwardHistory.Push(CaptureFolderLocation());
            FolderLocation previous = m_history.Pop();
            await OpenFolderAsync(previous.Folder, previous.DisplayName, parent: previous.Parent);
        }

        private async void Forward_Click(object sender, RoutedEventArgs e)
        {
            if (m_forwardHistory.Count == 0) return;
            if (m_currentFolder != null)
                m_history.Push(CaptureFolderLocation());
            FolderLocation next = m_forwardHistory.Pop();
            await OpenFolderAsync(next.Folder, next.DisplayName, parent: next.Parent);
        }

        private FolderLocation CaptureFolderLocation() => new FolderLocation
        {
            Folder = m_currentFolder,
            DisplayName = m_currentDisplayName,
            Parent = m_parentLocation
        };

        private async void Up_Click(object sender, RoutedEventArgs e)
        {
            var parent = m_parentLocation;
            if (parent != null)
                await OpenFolderAsync(parent.Folder, parent.DisplayName, true, parent: parent.Parent);
        }

        private void ItemsList_ContainerContentChanging(ListViewBase sender, ContainerContentChangingEventArgs e)
        {
            uint size = m_viewMode == "Extra" || m_viewMode == "Large" ? 128u : 64u;
            if (e.InRecycleQueue || !(e.Item is FileEntry entry) || entry.IsDirectory ||
                entry.ThumbnailRequested >= size || IsPackageExtension(entry.Extension) ||
                string.Equals(entry.Extension, ".exe", StringComparison.OrdinalIgnoreCase)) return;

            if (e.Phase == 0)
            {
                e.RegisterUpdateCallback(ItemsList_ContainerContentChanging);
                return;
            }

            entry.ThumbnailRequested = size;
            _ = LoadItemThumbnailAsync(entry, e.ItemContainer, size);
        }

        private async Task LoadItemThumbnailAsync(FileEntry entry, SelectorItem container, uint size)
        {
            await m_thumbnailSlots.WaitAsync();
            try
            {
                if (!ReferenceEquals(ItemsList.ItemFromContainer(container), entry))
                {
                    if (entry.ThumbnailRequested == size) entry.ThumbnailRequested = 0;
                    return;
                }
                if (!(await entry.ResolveAsync() is StorageFile file)) return;
                if (!ReferenceEquals(ItemsList.ItemFromContainer(container), entry))
                {
                    if (entry.ThumbnailRequested == size) entry.ThumbnailRequested = 0;
                    return;
                }
                using (StorageItemThumbnail thumbnail = await file.GetThumbnailAsync(
                    ThumbnailMode.SingleItem,
                    size,
                    ThumbnailOptions.UseCurrentScale | ThumbnailOptions.ResizeThumbnail))
                {
                    if (thumbnail == null) return;

                    var image = new BitmapImage();
                    await image.SetSourceAsync(thumbnail);
                    if (entry.ThumbnailRequested == size) entry.Thumbnail = image;
                }
            }
            catch
            {
                // Some providers do not expose thumbnails. Keep the packaged Windows
                // 11 icon as the fallback in that case.
            }
            finally
            {
                m_thumbnailSlots.Release();
            }
        }

        private async void Refresh_Click(object sender, RoutedEventArgs e)
        {
            if (m_currentFolder != null)
                await OpenFolderAsync(m_currentFolder, m_currentDisplayName, preserveSearch: true);
        }

        private void SearchBox_TextChanged(object sender, TextChangedEventArgs e)
        {
            if (m_activeTab != null)
                m_activeTab.SearchText = SearchBox.Text ?? string.Empty;
            ApplyFilter();
        }

        private void ApplyFilter()
        {
            string query = SearchBox?.Text?.Trim() ?? string.Empty;
            if (HomeHeader.Visibility == Visibility.Visible)
                foreach (Button tile in QuickFolders.Children)
                    tile.Visibility = ShellText.ContainsText(ShellText.Get((string)tile.Tag), query) ||
                        ((string)tile.Tag).IndexOf(query, StringComparison.OrdinalIgnoreCase) >= 0
                        ? Visibility.Visible : Visibility.Collapsed;
            PublishItems(query.Length == 0 ? m_allItems : m_allItems.Where(item =>
                item.Name.IndexOf(query, StringComparison.OrdinalIgnoreCase) >= 0 ||
                ShellText.ContainsText(item.Name, query)).ToList());
        }

        private void PublishItems(IReadOnlyList<FileEntry> items)
        {
            EndSelectionBox();
            if (ReferenceEquals(m_items, items)) { UpdateStatus(); return; }
            // Replacing ItemsSource removes the focused row. Move focus to a
            // stable command before XAML picks a new target in the toolbar.
            var focused = FocusManager.GetFocusedElement() as DependencyObject;
            if (ReferenceEquals(FindVisualAncestor<ListView>(focused), ItemsList))
                RefreshButton.Focus(FocusState.Programmatic);

            m_items = items;
            ItemsList.ItemsSource = items;
            UpdateStatus();
        }

        private void ItemsList_SelectionChanged(object sender, SelectionChangedEventArgs e)
        {
            if (!m_boxUpdating) UpdateStatus();
        }

        private void UpdateStatus()
        {
            if (StatusText == null) return;
            int selected = ItemsList?.SelectedItems?.Count ?? 0;
            UpdateToolbar(selected);
            int count = m_items.Count;
            if (HomeHeader?.Visibility == Visibility.Visible)
                count += QuickFolders.Children.Count(tile => tile.Visibility == Visibility.Visible);
            StatusText.Text = ShellText.Format("Items: {0}", count) +
                (selected > 0 ? "   |   " + ShellText.Format("Selected: {0}", selected) : "");
        }

        private void UpdateToolbar(int selected)
        {
            if (CutButton == null || CopyButton == null || PasteButton == null ||
                RenameButton == null || DeleteButton == null) return;

            CutButton.IsEnabled = CopyButton.IsEnabled = DeleteButton.IsEnabled = selected > 0;
            RenameButton.IsEnabled = selected == 1;
            PasteButton.IsEnabled = m_currentFolder != null && m_clipboardEntries.Count > 0 &&
                (!m_cutOperation || !m_cutPasteInProgress);
        }

        private static string FormatDate(DateTimeOffset value) =>
            value == default(DateTimeOffset) ? string.Empty : value.ToString("g", ShellText.FormattingCulture);

        private static string FormatSize(ulong bytes)
        {
            double value = bytes;
            int unit = 0;
            while (value >= 1024 && unit < FileSizeUnits.Length - 1)
            {
                value /= 1024;
                unit++;
            }
            return unit == 0 ? bytes.ToString(ShellText.FormattingCulture) + " B"
                : value.ToString(value >= 10 ? "0" : "0.0", ShellText.FormattingCulture) + " " + FileSizeUnits[unit];
        }

        internal static string GetFileIconPath(StorageFile file) => GetExtensionIconPath(file?.FileType);

        private static string GetExtensionIconPath(string fileType)
        {
            string extension = (fileType ?? string.Empty).ToLowerInvariant();
            if (extension == ".exe") return "files/windowprogram.ico";
            if (extension.Equals(".zip", StringComparison.OrdinalIgnoreCase) ||
                extension.Equals(".7z", StringComparison.OrdinalIgnoreCase) ||
                extension.Equals(".rar", StringComparison.OrdinalIgnoreCase)) return "folders/zip.ico";
            if (extension == ".png" || extension == ".jpg" || extension == ".jpeg" ||
                extension == ".gif" || extension == ".bmp" || extension == ".webp") return "files/image.ico";
            if (extension == ".mp4" || extension == ".mkv" || extension == ".avi" ||
                extension == ".mov" || extension == ".wmv") return "files/video.ico";
            if (extension == ".mp3" || extension == ".wav" || extension == ".flac" ||
                extension == ".m4a" || extension == ".wma") return "files/audio.ico";
            if (extension == ".doc" || extension == ".docx" || extension == ".rtf")
                return "files/office/worddocument.ico";
            if (extension == ".xls" || extension == ".xlsx" || extension == ".csv")
                return "files/office/excelsheet.ico";
            if (extension == ".ppt" || extension == ".pptx")
                return "files/office/powerpointpresent.ico";
            if (extension == ".txt" || extension == ".log") return "files/text.ico";
            if (extension == ".ini" || extension == ".config") return "files/configuration.ico";
            if (extension == ".url" || extension == ".htm" || extension == ".html") return "objects/globe.ico";
            if (extension == ".lnk" || extension == DesktopItems.ShortcutExtension) return "files/window.ico";
            return "files/generic.ico";
        }

        internal static BitmapImage CreatePackagedIcon(string relativePath)
        {
            return new BitmapImage(new Uri("ms-appx:///Assets/Files/Windows11Icons/" + relativePath));
        }

        private async void NewFolder_Click(object sender, RoutedEventArgs e)
        {
            var destination = m_currentFolder;
            if (destination == null) return;
            var nameBox = new TextBox { PlaceholderText = ShellText.Get("Folder name") };
            var dialog = new ContentDialog
            {
                Title = ShellText.Get("New folder"), Content = nameBox,
                PrimaryButtonText = ShellText.Get("Create"), CloseButtonText = ShellText.Get("Cancel")
            };
            if (await dialog.ShowAsync() != ContentDialogResult.Primary || string.IsNullOrWhiteSpace(nameBox.Text)) return;
            try
            {
                await destination.CreateFolderAsync(nameBox.Text.Trim(), CreationCollisionOption.GenerateUniqueName);
                await RefreshFolderIfCurrentAsync(destination);
            }
            catch (Exception) { await ShowOperationErrorAsync(ShellText.Get("CoreShell could not create that folder.")); }
        }

        private void Copy_Click(object sender, RoutedEventArgs e) => SetClipboard(sender, false);
        private void Cut_Click(object sender, RoutedEventArgs e) => SetClipboard(sender, true);

        private void SetClipboard(object sender, bool cut)
        {
            IReadOnlyList<FileEntry> entries = GetOperationEntries(sender);
            if (entries.Count == 0) return;
            m_clipboardEntries.Clear();
            m_clipboardEntries.AddRange(entries);
            m_cutOperation = cut;
            m_clipboardRevision++;
            UpdateStatus();
        }

        private async void Paste_Click(object sender, RoutedEventArgs e)
        {
            if (m_currentFolder == null || m_clipboardEntries.Count == 0) return;
            var destination = m_currentFolder;
            bool cut = m_cutOperation;
            if (cut && m_cutPasteInProgress) return;
            List<FileEntry> entries = m_clipboardEntries.ToList();
            int revision = m_clipboardRevision;
            if (cut) m_cutPasteInProgress = true;
            UpdateStatus();
            try
            {
                var items = await ResolveOperationItemsAsync(entries);
                if (items == null) return;
                FileOperationModel operation = FileOperationService.Instance.StartTransfer(
                    items, destination, cut ? FileOperationKind.Move : FileOperationKind.Copy);
                FileOperationResult result = await operation.Completion;
                if (cut && revision == m_clipboardRevision)
                    m_clipboardEntries.RemoveAll(entry => result.Succeeded.Contains((IStorageItem)entry.File ?? entry.Folder));
            }
            finally
            {
                if (cut) m_cutPasteInProgress = false;
                UpdateStatus();
            }
        }

        private async void Delete_Click(object sender, RoutedEventArgs e) =>
            await DeleteEntriesAsync(GetOperationEntries(sender), StorageDeleteOption.Default);

        private async Task DeleteEntriesAsync(IReadOnlyList<FileEntry> entries, StorageDeleteOption option)
        {
            if (entries.Count == 0 || m_deletePromptOpen) return;
            m_deletePromptOpen = true;
            try
            {
                bool permanent = option == StorageDeleteOption.PermanentDelete;
                string action = permanent ? ShellText.Get("Permanently delete") : ShellText.Get("Delete");
                string prompt = entries.Count != 1 ? ShellText.Format("Selected: {0}", entries.Count)
                    : permanent ? ShellText.Format("Permanently delete {0}?", entries[0].Name)
                    : ShellText.Format("Delete {0}?", entries[0].Name);
                var dialog = new ContentDialog
                {
                    Title = action, Content = prompt,
                    PrimaryButtonText = action, CloseButtonText = ShellText.Get("Cancel")
                };
                if (await dialog.ShowAsync() != ContentDialogResult.Primary) return;
                var items = await ResolveOperationItemsAsync(entries);
                if (items != null)
                    FileOperationService.Instance.StartTransfer(items, null, FileOperationKind.Delete, option);
            }
            finally
            {
                m_deletePromptOpen = false;
            }
        }

        private async void MoveTo_Click(object sender, RoutedEventArgs e)
        {
            IReadOnlyList<FileEntry> entries = GetOperationEntries(sender);
            if (entries.Count == 0) return;
            var picker = new FolderPicker();
            picker.FileTypeFilter.Add("*");
            StorageFolder destination = await picker.PickSingleFolderAsync();
            if (destination == null) return;
            var items = await ResolveOperationItemsAsync(entries);
            if (items != null)
                FileOperationService.Instance.StartTransfer(items, destination, FileOperationKind.Move);
        }

        private async void Rename_Click(object sender, RoutedEventArgs e)
        {
            FileEntry entry = GetEntry(sender);
            if (entry == null) return;
            var nameBox = new TextBox { Text = entry.Name };
            var dialog = new ContentDialog
            {
                Title = ShellText.Get("Rename"), Content = nameBox,
                PrimaryButtonText = ShellText.Get("Rename"), CloseButtonText = ShellText.Get("Cancel")
            };
            if (await dialog.ShowAsync() != ContentDialogResult.Primary || string.IsNullOrWhiteSpace(nameBox.Text)) return;
            try
            {
                var item = await entry.ResolveAsync();
                if (item == null) { await ShowOperationErrorAsync(ShellText.Get("This item is no longer available.")); return; }
                await item.RenameAsync(nameBox.Text.Trim(), NameCollisionOption.FailIfExists);
                await RefreshFolderIfCurrentAsync(entry.Parent);
            }
            catch (Exception) { await ShowOperationErrorAsync(ShellText.Get("CoreShell could not rename this item.")); }
        }

        private enum ExtractionMode { Here, Pick, Named, OpenFolder, Test }

        private static string ArchiveFolderName(string name)
        {
            string stem = System.IO.Path.GetFileNameWithoutExtension(name).TrimEnd(' ', '.');
            return stem.Length == 0 ? "Archive" : stem;
        }

        private async void ArchiveExtractHere_Click(object sender, RoutedEventArgs e) =>
            await ExtractSelectionAsync(sender, ExtractionMode.Here);

        private async void ArchiveExtractTo_Click(object sender, RoutedEventArgs e) =>
            await ExtractSelectionAsync(sender, ExtractionMode.Pick);

        private async void ArchiveExtractNamed_Click(object sender, RoutedEventArgs e) =>
            await ExtractSelectionAsync(sender, ExtractionMode.Named);

        private async void ArchiveExtractOpen_Click(object sender, RoutedEventArgs e) =>
            await ExtractSelectionAsync(sender, ExtractionMode.OpenFolder);

        private async void ArchiveTest_Click(object sender, RoutedEventArgs e) =>
            await ExtractSelectionAsync(sender, ExtractionMode.Test);

        private async Task ExtractSelectionAsync(object sender, ExtractionMode mode)
        {
            try
            {
                var entries = GetOperationEntries(sender).Where(x => x.IsArchive).ToArray();
                var tab = m_activeTab;
                var original = m_currentFolder;
                StorageFolder chosen = null;
                if (mode == ExtractionMode.Pick)
                {
                    var picker = new FolderPicker { SuggestedStartLocation = PickerLocationId.Downloads };
                    picker.FileTypeFilter.Add("*");
                    chosen = await picker.PickSingleFolderAsync();
                    if (chosen == null) return;
                }

                foreach (var entry in entries)
                {
                    if (!(await entry.ResolveAsync() is StorageFile file))
                        throw new InvalidOperationException(ShellText.Get("This item is no longer available."));
                    var destination = chosen ?? entry.Parent ?? original;
                    StorageFolder parent = null;
                    if (mode != ExtractionMode.Test && destination == null)
                        throw new InvalidOperationException(ShellText.Get("This item is no longer available."));
                    if (mode == ExtractionMode.Named || mode == ExtractionMode.OpenFolder)
                    {
                        parent = destination;
                        destination = await parent.CreateFolderAsync(ArchiveFolderName(file.Name),
                            CreationCollisionOption.GenerateUniqueName);
                    }
                    var operation = FileOperationService.Instance.StartExtraction(file, destination,
                        mode == ExtractionMode.Test, parent);
                    var result = await operation.Completion;
                    if (result.Cancelled) break;
                    if (mode == ExtractionMode.OpenFolder && result.Errors.Count == 0 &&
                        m_activeTab == tab && original == m_currentFolder && IsLoaded)
                        await OpenFolderAsync(destination, destination.DisplayName, true, parent: CaptureFolderLocation());
                }
            }
            catch (Exception error) { await ShowOperationErrorAsync(error.Message); }
        }

        private async void ArchiveOpen_Click(object sender, RoutedEventArgs e)
        {
            FileEntry entry = GetEntry(sender);
            if (entry != null && await entry.ResolveAsync() is StorageFile file) await OpenArchivePreviewAsync(file);
        }

        private async void CompressZip_Click(object sender, RoutedEventArgs e) =>
            await CompressEntryAsync(sender, false);

        private async void CompressSevenZip_Click(object sender, RoutedEventArgs e) =>
            await CompressEntryAsync(sender, true);

        private async Task OpenArchivePreviewAsync(StorageFile archive)
        {
            string password = null;
            while (true)
            {
                try
                {
                    IReadOnlyList<ArchiveEntryInfo> entries = await ArchiveService.ListAsync(archive, password);
                    var list = new ListView
                    {
                        ItemsSource = entries,
                        DisplayMemberPath = nameof(ArchiveEntryInfo.DisplayText),
                        SelectionMode = ListViewSelectionMode.Single,
                        MinWidth = 520,
                        MaxHeight = 430
                    };
                    var content = new StackPanel { Spacing = 8 };
                    content.Children.Add(new TextBlock
                    {
                        Text = ShellText.Format("Items: {0}", entries.Count),
                        Opacity = 0.7
                    });
                    content.Children.Add(list);
                    ContentDialogResult result = await new ContentDialog
                    {
                        Title = archive.Name,
                        Content = content,
                        PrimaryButtonText = ShellText.Get("Extract all..."),
                        CloseButtonText = ShellText.Get("Close"),
                        DefaultButton = ContentDialogButton.Close
                    }.ShowAsync();
                    if (result == ContentDialogResult.Primary)
                    {
                        var picker = new FolderPicker { SuggestedStartLocation = PickerLocationId.Downloads };
                        picker.FileTypeFilter.Add("*");
                        StorageFolder folder = await picker.PickSingleFolderAsync();
                        if (folder != null) FileOperationService.Instance.StartExtraction(archive, folder, initialPassword: password);
                    }
                    return;
                }
                catch (ArchivePasswordRequiredException)
                {
                    password = await RequestArchivePasswordAsync(archive.Name);
                    if (password == null) return;
                }
                catch (Exception error)
                {
                    await ShowOperationErrorAsync(ShellText.Get("The archive could not be opened.") + " " + error.Message);
                    return;
                }
            }
        }

        private async Task CompressEntryAsync(object sender, bool sevenZip)
        {
            var entry = GetEntry(sender);
            var destination = entry?.Parent ?? m_currentFolder;
            if (entry == null || destination == null) return;
            var selectedEntries = GetOperationEntries(sender);
            var items = await ResolveOperationItemsAsync(selectedEntries);
            if (items == null || items.Count == 0) return;
            string extension = sevenZip ? ".7z" : ".zip";
            string baseName = selectedEntries.Count == 1
                ? (entry.IsDirectory ? entry.Name : System.IO.Path.GetFileNameWithoutExtension(entry.Name))
                : "Archive";
            if (string.IsNullOrEmpty(baseName)) baseName = entry.Name;
            FileOperationService.Instance.StartCompression(items, destination, baseName + extension, sevenZip);
        }

        private async void RefreshAfterFileOperation(FileOperationModel operation)
        {
            if (m_currentFolder == null) return;
            if (operation.AffectedFolderPaths.Count > 0 && !operation.AffectedFolderPaths.Any(path =>
                string.Equals(path, m_currentFolder.Path, StringComparison.OrdinalIgnoreCase) ||
                FileTransferService.IsDescendant(m_currentFolder.Path, path))) return;
            if (Visibility != Visibility.Visible || SettingsPage.Visibility == Visibility.Visible)
            {
                m_refreshFolderOnRestore = true;
                return;
            }
            StorageFolder folder = m_currentFolder;
            try
            {
                await OpenFolderAsync(folder, m_currentDisplayName, false, false, true);
            }
            catch { }
        }

        private Task RefreshFolderIfCurrentAsync(StorageFolder folder)
        {
            if (folder == null || m_currentFolder == null || !folder.IsEqual(m_currentFolder))
                return Task.CompletedTask;
            return OpenFolderAsync(m_currentFolder, m_currentDisplayName, preserveSearch: true);
        }

        private async Task<IReadOnlyList<IStorageItem>> ResolveOperationItemsAsync(IReadOnlyList<FileEntry> entries)
        {
            var items = await StorageItemsAsync(entries);
            if (items.Count == entries.Count) return items;
            await ShowOperationErrorAsync(ShellText.Get("Some selected items are no longer available. Refresh the folder and try again."));
            return null;
        }

        private static async Task<IReadOnlyList<IStorageItem>> StorageItemsAsync(IEnumerable<FileEntry> entries)
        {
            var items = new List<IStorageItem>();
            foreach (var entry in entries)
            {
                var item = await entry.ResolveAsync();
                if (item != null) items.Add(item);
            }
            return items;
        }

        private static async Task<string> RequestArchivePasswordAsync(string archiveName)
        {
            var password = new PasswordBox { PlaceholderText = ShellText.Get("Password"), MinWidth = 320 };
            var dialog = new ContentDialog
            {
                Title = ShellText.Get("Password required"),
                Content = new StackPanel
                {
                    Spacing = 10,
                    Children =
                    {
                        new TextBlock { Text = ShellText.Format("{0} is encrypted. Enter its password.", archiveName), TextWrapping = TextWrapping.Wrap },
                        password
                    }
                },
                PrimaryButtonText = ShellText.Get("Continue"),
                CloseButtonText = ShellText.Get("Cancel"),
                DefaultButton = ContentDialogButton.Primary
            };
            return await dialog.ShowAsync() == ContentDialogResult.Primary ? password.Password : null;
        }

        private FileEntry GetEntry(object sender)
        {
            if (sender is MenuFlyoutItem menu && menu.Tag is MenuSelection selection)
                return selection.Target;
            return ItemsList.SelectedItem as FileEntry;
        }

        private IReadOnlyList<FileEntry> GetOperationEntries(object sender)
        {
            if (sender is MenuFlyoutItem menu && menu.Tag is MenuSelection selection)
                return selection.Entries;
            return ItemsList.SelectedItems.OfType<FileEntry>().ToList();
        }

        private string GetLocationDisplayName(string location, StorageFolder folder)
        {
            return location == "Removable media" ? GetRemovableMediaName(folder) : location.TrimEnd(System.IO.Path.DirectorySeparatorChar);
        }

        private void RestoreRemovableMediaName()
        {
            object savedName;
            if (ApplicationData.Current.LocalSettings.Values.TryGetValue(RemovableMediaNameKey, out savedName))
                RemovableMediaItem.Content = savedName as string ?? ShellText.Get("Removable media");
        }

        private void SaveRemovableMediaName(StorageFolder folder)
        {
            string name = GetRemovableMediaName(folder);
            ApplicationData.Current.LocalSettings.Values[RemovableMediaNameKey] = name;
            RemovableMediaItem.Content = name;
        }

        private static string GetRemovableMediaName(StorageFolder folder)
        {
            string path = folder?.Path ?? string.Empty;
            string root = System.IO.Path.GetPathRoot(path);
            string drive = string.IsNullOrWhiteSpace(root) ? "Removable media" : root.TrimEnd(System.IO.Path.DirectorySeparatorChar);
            string label = string.IsNullOrWhiteSpace(folder?.DisplayName) ? folder?.Name : folder.DisplayName;
            return string.IsNullOrWhiteSpace(label) ? drive : drive + " - " + label;
        }

        private async Task ShowOperationErrorAsync(string message)
        {
            await new ContentDialog { Title = ShellText.Get("Files"), Content = message, CloseButtonText = "OK" }.ShowAsync();
        }

        private sealed class FolderLocation
        {
            public StorageFolder Folder { get; set; }
            public string DisplayName { get; set; }
            public FolderLocation Parent { get; set; }
        }

        private sealed class FileTabState
        {
            public bool NewTab = true;
            public StorageFolder CurrentFolder { get; set; }
            public FolderLocation ParentLocation { get; set; }
            public string DisplayName { get; set; } = "Home";
            public string SearchText { get; set; } = string.Empty;
            public Stack<FolderLocation> History { get; } = new Stack<FolderLocation>();
            public Stack<FolderLocation> ForwardHistory { get; } = new Stack<FolderLocation>();
            public Muxc.TabViewItem TabItem { get; set; }
            public object SelectedNavigationItem { get; set; }
        }

        private sealed class FileEntry : INotifyPropertyChanged
        {
            public string Name { get; set; }
            public string Kind { get; set; }
            public ImageSource FallbackIcon { get; set; }
            public string SizeText { get; set; }
            public string DateModifiedText { get; set; }
            public StorageFolder Folder { get; set; }
            public StorageFile File { get; set; }
            public StorageFolder Parent { get; set; }
            public bool Directory { get; set; }
            public bool IsDirectory => Directory || Folder != null;
            public string Extension => IsDirectory ? string.Empty : System.IO.Path.GetExtension(Name);
            public string Path => File?.Path ?? Folder?.Path ??
                (string.IsNullOrEmpty(Parent?.Path) ? null : System.IO.Path.Combine(Parent.Path, Name));
            public bool IsArchive
            {
                get
                {
                    switch (Extension.ToLowerInvariant())
                    {
                        case ".zip": case ".rar": case ".7z": return true;
                        default: return false;
                    }
                }
            }
            public Visibility ArchiveVisibility => IsArchive ? Visibility.Visible : Visibility.Collapsed;
            public uint ThumbnailRequested { get; set; }

            public async Task<IStorageItem> ResolveAsync()
            {
                var cached = (IStorageItem)File ?? Folder;
                if (cached != null)
                    return string.Equals(cached.Name, Name, StringComparison.Ordinal) ? cached : null;
                if (Parent == null) return null;
                try
                {
                    var item = await Parent.TryGetItemAsync(Name);
                    cached = (IStorageItem)File ?? Folder;
                    if (cached != null)
                        return string.Equals(cached.Name, Name, StringComparison.Ordinal) ? cached : null;
                    if (item == null || (item is StorageFolder) != IsDirectory) return null;
                    File = item as StorageFile;
                    Folder = item as StorageFolder;
                    return item;
                }
                catch (Exception error)
                {
                    ShellDiagnostics.RecordException("Resolving Files entry", error);
                    return null;
                }
            }
            private ImageSource m_thumbnail;
            public ImageSource Thumbnail
            {
                get => m_thumbnail;
                set
                {
                    if (ReferenceEquals(m_thumbnail, value)) return;
                    m_thumbnail = value;
                    PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(Thumbnail)));
                    PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(IconVisibility)));
                }
            }
            public Visibility IconVisibility => Thumbnail == null ? Visibility.Visible : Visibility.Collapsed;
            public event PropertyChangedEventHandler PropertyChanged;
        }
    }
}
