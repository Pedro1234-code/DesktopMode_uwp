using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using System.Threading.Tasks;
using Windows.Storage;

namespace factoryos_10x_shell.Services.Helpers
{
    internal enum TaskbarSearchMode
    {
        IconOnly,
        SearchBox,
        Hidden
    }

    internal enum TaskbarSizeMode
    {
        Small,
        Medium,
        Big
    }

    public class AppState
    {
        private static AppState _instance;
        public static AppState Instance => _instance ?? (_instance = new AppState());

        private const string ShellColorModeKey = "ShellColorMode";
        internal Windows.UI.Xaml.ElementTheme ShellColorMode
        {
            get
            {
                switch (ApplicationData.Current.LocalSettings.Values[ShellColorModeKey] as string)
                {
                    case "Light": return Windows.UI.Xaml.ElementTheme.Light;
                    case "Dark": return Windows.UI.Xaml.ElementTheme.Dark;
                    default: return Windows.UI.Xaml.ElementTheme.Default;
                }
            }
            set
            {
                ApplicationData.Current.LocalSettings.Values[ShellColorModeKey] = value.ToString();
                if (Windows.UI.Xaml.Window.Current?.Content is Windows.UI.Xaml.FrameworkElement root)
                    root.RequestedTheme = value;
            }
        }

        internal string DefaultWallpaper(Windows.UI.Xaml.ElementTheme theme) => UseWindows11Skin
            ? "ms-appx:///Assets/Windows11/wallpaper_" + (theme == Windows.UI.Xaml.ElementTheme.Dark ? "dark" : "white") + ".jpg"
            : "ms-appx:///10x.png";

        public event Action ShellSkinChanged;
        public bool UseWindows11Skin
        {
            get => !Equals(ApplicationData.Current.LocalSettings.Values["ShellSkin"], "Windows10X");
            set
            {
                if (UseWindows11Skin == value) return;
                ApplicationData.Current.LocalSettings.Values["ShellSkin"] = value ? "Windows11" : "Windows10X";
                ShellSkinChanged?.Invoke();
            }
        }

        internal bool DisableNavigationSounds
        {
            get => ApplicationData.Current.LocalSettings.Values["DisableNavigationSounds"] as bool? ?? false;
            set
            {
                ApplicationData.Current.LocalSettings.Values["DisableNavigationSounds"] = value;
                ApplyNavigationSoundPreference();
            }
        }

        internal void ApplyNavigationSoundPreference()
        {
            Windows.UI.Xaml.ElementSoundPlayer.State = DisableNavigationSounds
                ? Windows.UI.Xaml.ElementSoundPlayerState.Off
                : Windows.UI.Xaml.ElementSoundPlayerState.Auto;
        }

        public event Action TaskbarPreferencesChanged;
        internal TaskbarSizeMode TaskbarSize
        {
            get
            {
                var value = ApplicationData.Current.LocalSettings.Values["TaskbarSize"] as int?;
                return value == (int)TaskbarSizeMode.Small ? TaskbarSizeMode.Small
                    : value == (int)TaskbarSizeMode.Medium ? TaskbarSizeMode.Medium
                    : value == (int)TaskbarSizeMode.Big ? TaskbarSizeMode.Big
                    : UseWindows11Skin ? TaskbarSizeMode.Medium : TaskbarSizeMode.Big;
            }
            set
            {
                if (TaskbarSize == value) return;
                ApplicationData.Current.LocalSettings.Values["TaskbarSize"] = (int)value;
                TaskbarPreferencesChanged?.Invoke();
            }
        }

        // Windows 11 has separate preferences so switching skins preserves 10X sizing.
        internal static readonly int[] TaskbarScaleOptions = { 0, 100, 125, 150, 175, 200, 225, 250, 300, -1 };

        internal int TaskbarScalePercent
        {
            get
            {
                int value = ApplicationData.Current.LocalSettings.Values["Windows11TaskbarScale"] as int? ?? 0;
                return Array.IndexOf(TaskbarScaleOptions, value) >= 0 ? value : 0;
            }
            set
            {
                if (Array.IndexOf(TaskbarScaleOptions, value) < 0 || value == TaskbarScalePercent) return;
                ApplicationData.Current.LocalSettings.Values["Windows11TaskbarScale"] = value;
                RefreshTaskbarMetrics();
            }
        }

        internal int CustomTaskbarScale
        {
            get => Math.Max(75, Math.Min(300, ApplicationData.Current.LocalSettings.Values["Windows11TaskbarCustomScale"] as int? ?? 125));
            set
            {
                value = Math.Max(75, Math.Min(300, value));
                if (value == CustomTaskbarScale) return;
                ApplicationData.Current.LocalSettings.Values["Windows11TaskbarCustomScale"] = value;
                RefreshTaskbarMetrics();
            }
        }

        internal bool CompactTaskbar
        {
            get => ApplicationData.Current.LocalSettings.Values["Windows11TaskbarCompact"] as bool? ?? false;
            set
            {
                if (value == CompactTaskbar) return;
                ApplicationData.Current.LocalSettings.Values["Windows11TaskbarCompact"] = value;
                RefreshTaskbarMetrics();
            }
        }

        internal void RefreshTaskbarMetrics() => TaskbarPreferencesChanged?.Invoke();

        internal double TaskbarPixelsPerUnit =>
            Windows.Graphics.Display.DisplayInformation.GetForCurrentView().RawPixelsPerViewPixel *
            (MainPage.CurrentPage?.DesktopScale ?? 1.0);

        internal double TaskbarHeightInPixels => GetTaskbarHeightInPixels(TaskbarPixelsPerUnit);

        internal double GetTaskbarHeightInPixels(double pixelsPerUnit)
        {
            if (!UseWindows11Skin)
            {
                var size = TaskbarSize;
                return size == TaskbarSizeMode.Small ? 45 : size == TaskbarSizeMode.Big ? 69 : 57;
            }

            // Manual percentages target physical pixels regardless of the outer Xbox transform.
            int percent = TaskbarScalePercent;
            double scale = percent == 0 ? pixelsPerUnit : (percent < 0 ? CustomTaskbarScale : percent) / 100.0;
            return Math.Round((CompactTaskbar ? 36 : 48) * scale, MidpointRounding.AwayFromZero);
        }

        internal TaskbarSearchMode Windows11TaskbarSearchMode
        {
            get
            {
                var value = ApplicationData.Current.LocalSettings.Values["Windows11TaskbarSearchMode"] as int?;
                return value == (int)TaskbarSearchMode.SearchBox ? TaskbarSearchMode.SearchBox
                    : value == (int)TaskbarSearchMode.Hidden ? TaskbarSearchMode.Hidden
                    : TaskbarSearchMode.IconOnly;
            }
            set
            {
                if (Windows11TaskbarSearchMode == value) return;
                ApplicationData.Current.LocalSettings.Values["Windows11TaskbarSearchMode"] = (int)value;
                TaskbarPreferencesChanged?.Invoke();
            }
        }

        public bool TaskbarAutoHide
        {
            get => ApplicationData.Current.LocalSettings.Values["TaskbarAutoHide"] as bool? ?? false;
            set { ApplicationData.Current.LocalSettings.Values["TaskbarAutoHide"] = value; TaskbarPreferencesChanged?.Invoke(); }
        }
        public bool TaskbarAlignLeft
        {
            get => ApplicationData.Current.LocalSettings.Values["TaskbarAlignLeft"] as bool? ?? false;
            set { ApplicationData.Current.LocalSettings.Values["TaskbarAlignLeft"] = value; TaskbarPreferencesChanged?.Invoke(); }
        }

        private bool _isBgChangeButtonVisible;
        public bool IsBgChangeButtonVisible
        {
            get => _isBgChangeButtonVisible;
            set
            {
                if (_isBgChangeButtonVisible != value)
                {
                    _isBgChangeButtonVisible = value;
                    OnBgChangeButtonVisibilityChanged?.Invoke(_isBgChangeButtonVisible);
                }
            }
        }


        public event Action<bool> OnBgChangeButtonVisibilityChanged;

        public bool IsFilesOpen { get; private set; }
        public bool IsFilesMinimized { get; private set; }
        public event Action<bool> OnFilesRequested;
        public event Action<string> OnFilesRevealRequested;
        public event Action OnFilesStateChanged;
        public event Action OnFilesActivated;

        public void RequestFilesOpen(bool resetHome = false) => OnFilesRequested?.Invoke(resetHome);
        public void RequestFilesReveal(string path)
        {
            if (!string.IsNullOrWhiteSpace(path)) OnFilesRevealRequested?.Invoke(path);
        }

        public void SetFilesWindowState(bool isOpen, bool isMinimized)
        {
            if (IsFilesOpen == isOpen && IsFilesMinimized == isMinimized) return;
            IsFilesOpen = isOpen;
            IsFilesMinimized = isMinimized;
            OnFilesStateChanged?.Invoke();
        }

        public void ActivateFiles() => OnFilesActivated?.Invoke();

        public bool IsNotepadOpen { get; private set; }
        public bool IsNotepadMinimized { get; private set; }
        public event Action OnNotepadRequested;
        public event Action OnNotepadStateChanged;
        public event Action OnNotepadActivated;
        private StorageFile m_pendingNotepadFile;

        public void RequestNotepadOpen(StorageFile file = null)
        {
            m_pendingNotepadFile = file;
            OnNotepadRequested?.Invoke();
        }

        public StorageFile TakePendingNotepadFile()
        {
            StorageFile file = m_pendingNotepadFile;
            m_pendingNotepadFile = null;
            return file;
        }

        public void SetNotepadWindowState(bool isOpen, bool isMinimized)
        {
            if (IsNotepadOpen == isOpen && IsNotepadMinimized == isMinimized) return;
            IsNotepadOpen = isOpen;
            IsNotepadMinimized = isMinimized;
            OnNotepadStateChanged?.Invoke();
        }

        public void ActivateNotepad() => OnNotepadActivated?.Invoke();

        public bool IsSettingsOpen { get; private set; }
        public bool IsSettingsMinimized { get; private set; }
        public event Action OnSettingsRequested;
        public event Action OnSettingsStateChanged;
        public event Action OnSettingsActivated;
        public event Action<string> OnWallpaperRequested;

        public void RequestSettingsOpen() => OnSettingsRequested?.Invoke();
        public void SetSettingsWindowState(bool isOpen, bool isMinimized)
        {
            if (IsSettingsOpen == isOpen && IsSettingsMinimized == isMinimized) return;
            IsSettingsOpen = isOpen;
            IsSettingsMinimized = isMinimized;
            OnSettingsStateChanged?.Invoke();
        }
        public void ActivateSettings() => OnSettingsActivated?.Invoke();
        public void RequestWallpaper(string uri) => OnWallpaperRequested?.Invoke(uri);

        public bool IsStoreOpen { get; private set; }
        public bool IsStoreMinimized { get; private set; }
        public event Action OnStoreRequested;
        public event Action OnStoreStateChanged;
        public event Action OnStoreActivated;

        public void RequestStoreOpen() => OnStoreRequested?.Invoke();
        public void ActivateStore() => OnStoreActivated?.Invoke();

        public void SetStoreWindowState(bool isOpen, bool isMinimized)
        {
            if (IsStoreOpen == isOpen && IsStoreMinimized == isMinimized) return;
            IsStoreOpen = isOpen;
            IsStoreMinimized = isMinimized;
            OnStoreStateChanged?.Invoke();
        }

        public bool IsCalculatorOpen { get; private set; }
        public bool IsCalculatorMinimized { get; private set; }
        public event Action OnCalculatorRequested;
        public event Action OnCalculatorStateChanged;
        public event Action OnCalculatorActivated;

        public void RequestCalculatorOpen() => OnCalculatorRequested?.Invoke();
        public void SetCalculatorWindowState(bool isOpen, bool isMinimized)
        {
            if (IsCalculatorOpen == isOpen && IsCalculatorMinimized == isMinimized) return;
            IsCalculatorOpen = isOpen;
            IsCalculatorMinimized = isMinimized;
            OnCalculatorStateChanged?.Invoke();
        }
        public void ActivateCalculator() => OnCalculatorActivated?.Invoke();

        public bool IsFirefoxOpen { get; private set; }
        public bool IsFirefoxMinimized { get; private set; }
        public event Action OnFirefoxRequested;
        public event Action OnFirefoxStateChanged;
        public event Action OnFirefoxActivated;
        private StorageFile m_pendingFirefoxFile;
        private readonly Queue<string> m_pendingFirefoxUrls = new Queue<string>();
        public event Action OnFirefoxUrlRequested;
        public bool HasPendingFirefoxUrls => m_pendingFirefoxUrls.Count > 0;

        public void RequestFirefoxUrl(string url)
        {
            if (!Uri.TryCreate(url, UriKind.Absolute, out Uri uri) ||
                (uri.Scheme != Uri.UriSchemeHttp && uri.Scheme != Uri.UriSchemeHttps)) return;
            m_pendingFirefoxUrls.Enqueue(uri.AbsoluteUri);
            OnFirefoxUrlRequested?.Invoke();
        }

        public string TakePendingFirefoxUrl() => m_pendingFirefoxUrls.Count == 0
            ? null : m_pendingFirefoxUrls.Dequeue();

        public void RequestFirefoxOpen(StorageFile file = null)
        {
            m_pendingFirefoxFile = file;
            OnFirefoxRequested?.Invoke();
        }

        public bool HasPendingFirefoxFile => m_pendingFirefoxFile != null;

        public StorageFile TakePendingFirefoxFile()
        {
            StorageFile file = m_pendingFirefoxFile;
            m_pendingFirefoxFile = null;
            return file;
        }
        public void SetFirefoxWindowState(bool isOpen, bool isMinimized)
        {
            if (IsFirefoxOpen == isOpen && IsFirefoxMinimized == isMinimized) return;
            IsFirefoxOpen = isOpen;
            IsFirefoxMinimized = isMinimized;
            OnFirefoxStateChanged?.Invoke();
        }
        public void ActivateFirefox() => OnFirefoxActivated?.Invoke();
    }
}
