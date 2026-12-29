using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Reflection;
using Windows.Data.Json;
using Windows.System.UserProfile;

namespace factoryos_10x_shell
{
    // Each catalog has an English source column followed by one column per locale.
    // Only the preferred column and the English keys stay in memory.
    internal static class ShellText
    {
        private const string Prefix = "DesktopMode.Text.";
        internal static string LanguageTag { get; private set; } = "en-US";
        internal static string Language { get; private set; } = ChooseLanguage();
        internal static CultureInfo FormattingCulture { get; private set; } = ChooseFormattingCulture();
        internal static bool RightToLeft => Language == "ar" || Language == "fa" || Language == "he";
        private static Dictionary<string, string> Setup = ReadCatalogs(true);
        private static Dictionary<string, string> Strings = ReadCatalogs(false);

        private static string ChooseLanguage()
        {
            using (var reader = Open(Prefix + "SetupControls.tsv"))
            {
                var header = reader?.ReadLine();
                if (string.IsNullOrEmpty(header)) return "en";
                var supported = new HashSet<string>(header.Split('\t'), StringComparer.Ordinal);
                var saved = Windows.Storage.ApplicationData.Current.LocalSettings.Values["ShellLanguage"] as string;
                if (saved != null && supported.Contains(saved))
                {
                    LanguageTag = TagFor(saved);
                    return saved;
                }
                foreach (var tag in GlobalizationPreferences.Languages)
                {
                    var code = tag.Split('-')[0].ToLowerInvariant();
                    if (code == "no")
                    {
                        code = "nb";
                    }
                    if (!supported.Contains(code)) continue;
                    try
                    {
                        LanguageTag = CultureInfo.CreateSpecificCulture(code == "nb" && tag.Equals("no", StringComparison.OrdinalIgnoreCase)
                            ? "nb-NO" : tag).Name;
                    }
                    catch (CultureNotFoundException) { LanguageTag = code; }
                    return code;
                }
            }
            return "en";
        }

        private static CultureInfo ChooseFormattingCulture()
        {
            try { return CultureInfo.GetCultureInfo(LanguageTag); }
            catch (CultureNotFoundException) { return CultureInfo.CurrentCulture; }
        }

        private static StreamReader Open(string name)
        {
            var stream = typeof(ShellText).GetTypeInfo().Assembly.GetManifestResourceStream(name);
            return stream == null ? null : new StreamReader(stream);
        }

        private static Dictionary<string, string> ReadCatalogs(bool setup, string language = null)
        {
            var strings = new Dictionary<string, string>(StringComparer.Ordinal);
            foreach (var name in typeof(ShellText).GetTypeInfo().Assembly.GetManifestResourceNames())
            {
                if (!name.StartsWith(Prefix, StringComparison.Ordinal) || !name.EndsWith(".tsv", StringComparison.Ordinal)) continue;
                if (name.StartsWith(Prefix + "Setup", StringComparison.Ordinal) != setup) continue;
                using (var reader = Open(name))
                {
                    var header = reader?.ReadLine();
                    if (string.IsNullOrEmpty(header)) continue;
                    int column = Array.IndexOf(header.Split('\t'), language ?? Language);
                    if (column < 0) continue;
                    string line;
                    while ((line = reader.ReadLine()) != null)
                    {
                        var cells = line.Split('\t');
                        if (column < cells.Length && cells[column].Length > 0)
                            strings[cells[0]] = cells[column];
                    }
                }
            }
            return strings;
        }

        internal static string Get(string source) =>
            source != null && (Strings.TryGetValue(source, out var text) || Setup.TryGetValue(source, out text)) ? text : source;

        internal static string Format(string source, params object[] args) =>
            string.Format(FormattingCulture, Get(source), args);

        internal static bool ContainsText(string text, string query) =>
            FormattingCulture.CompareInfo.IndexOf(text, query, CompareOptions.IgnoreCase) >= 0;

        internal static string AppName(string appId, string displayName)
        {
            switch (appId?.ToUpperInvariant())
            {
                case "CORESHELL.FILES": return Get("Files");
                case "CORESHELL.NOTEPAD": return Get("Notepad");
                case "CORESHELL.SETTINGS": return Get("Settings");
                case "CORESHELL.CALCULATOR": return Get("Calculator");
                case "CORESHELL.TERMINAL": return Get("Terminal");
                default: return displayName;
            }
        }

        internal static string TagFor(string code)
        {
            if (code == Language) return LanguageTag;
            return code == "pt" ? "pt-BR" : code == "zh" ? "zh-CN" : CultureInfo.CreateSpecificCulture(code).Name;
        }

        internal static JsonObject Languages()
        {
            var list = new JsonObject();
            using (var reader = Open(Prefix + "SetupControls.tsv"))
            {
                foreach (var code in (reader?.ReadLine() ?? "en").Split('\t'))
                {
                    try { list[code] = JsonValue.CreateStringValue(CultureInfo.GetCultureInfo(TagFor(code)).NativeName); }
                    catch (CultureNotFoundException) { }
                }
            }
            return list;
        }

        internal static string PreferredLanguage
        {
            get => Windows.Storage.ApplicationData.Current.LocalSettings.Values["ShellLanguage"] as string ?? Language;
            set => Windows.Storage.ApplicationData.Current.LocalSettings.Values["ShellLanguage"] = value;
        }

        internal static void SaveLanguage(string code)
        {
            PreferredLanguage = code;
            if (code == Language) return;
            LanguageTag = TagFor(code);
            Language = code;
            FormattingCulture = ChooseFormattingCulture();
            Setup = ReadCatalogs(true);
            Strings = ReadCatalogs(false);
        }

        internal static string SetupJson(string code = null)
        {
            var result = new JsonObject();
            foreach (var pair in (code == null || code == Language ? Setup : ReadCatalogs(true, code)))
                result[pair.Key] = JsonValue.CreateStringValue(pair.Value);
            return result.Stringify();
        }
    }

    [Windows.UI.Xaml.Markup.MarkupExtensionReturnType(ReturnType = typeof(string))]
    public sealed class TranslateExtension : Windows.UI.Xaml.Markup.MarkupExtension
    {
        public string Text { get; set; }
        protected override object ProvideValue() => ShellText.Get(Text);
    }
}
