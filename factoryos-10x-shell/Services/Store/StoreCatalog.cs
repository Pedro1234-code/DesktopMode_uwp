using System;
using System.Collections.Generic;
using System.Linq;
using System.Net.Http;
using System.Threading;
using System.Threading.Tasks;
using Newtonsoft.Json.Linq;
using Windows.Globalization;
using Windows.System.Profile;
using factoryos_10x_shell.Controls;

namespace factoryos_10x_shell.Services.Store
{
    internal static class StoreCatalog
    {
        internal static readonly HttpClient Client = new HttpClient();
        internal static string Family => AnalyticsInfo.VersionInfo.DeviceFamily;
        private static string Market => new GeographicRegion().CodeTwoLetter;
        private static string Language => ApplicationLanguages.Languages.FirstOrDefault() ?? "en-US";
        internal static async Task<(StorePreviewProduct[] Items, int? NextPage)> CollectionAsync(string media, string ranking, int page)
        {
            string url = "https://apps.microsoft.com/api/Reco/GetComputedProductsList?filteredCategories=AllProducts" +
                "&listName=" + Uri.EscapeDataString(ranking) + "&mediaType=" + Uri.EscapeDataString(media) +
                "&noItems=24&pgNo=" + page.ToString(System.Globalization.CultureInfo.InvariantCulture) +
                "&gl=" + Uri.EscapeDataString(Market) + "&hl=" + Uri.EscapeDataString(Language);
            using (var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(20)))
            {
                var result = ParseCollection(await GetAsync(url, timeout.Token), media, page);
                if (Family != "Windows.Xbox") return result;
                var visible = await XboxProductsAsync(result.Items.Select(item => item.Id), true, timeout.Token);
                return (result.Items.Where(item => visible.Contains(item.Id)).ToArray(), result.NextPage);
            }
        }

        private static (StorePreviewProduct[] Items, int? NextPage) ParseCollection(JObject json, string media, int page)
        {
            var list = json["productsList"] as JArray;
            if (list == null) throw new InvalidOperationException("The Store returned an invalid collection.");
            // The public rankings can return every card with isBrowsable=false.
            // The inclusion criteria here are the requested collection and usable card data.
            var cards = list.OfType<JObject>()
                .Select(p => MakeCard(p, p, "title", "description", "imageType", "url", media))
                .Where(p => p != null).GroupBy(p => p.Id).Select(g => g.First()).ToArray();
            int? nextPage = (int?)json["nextPageNumber"];
            return (cards, (bool?)json["hasMorePages"] == true && nextPage > page ? nextPage : null);
        }

        internal static async Task<JObject[]> ProductsAsync(string ids, CancellationToken token)
        {
            var json = await GetAsync("https://displaycatalog.mp.microsoft.com/v7.0/products?bigIds=" +
                Uri.EscapeDataString(ids) + "&market=" + Market + "&languages=" + Language + ",en-US", token);
            return json["Products"]?.OfType<JObject>().ToArray() ?? Array.Empty<JObject>();
        }

        internal static async Task<JObject> ProductForFamilyAsync(string family, CancellationToken token)
        {
            var json = await GetAsync("https://displaycatalog.mp.microsoft.com/v7.0/products/lookup?alternateId=PackageFamilyName&value=" +
                Uri.EscapeDataString(family) + "&market=" + Market + "&languages=" + Language + ",en-US", token);
            return json["Products"]?.OfType<JObject>()
                .FirstOrDefault(p => string.Equals((string)p.SelectToken("Properties.PackageFamilyName"), family, StringComparison.OrdinalIgnoreCase));
        }

        internal static StorePreviewProduct Card(JObject product)
        {
            var local = product["LocalizedProperties"]?.First as JObject;
            if (local == null) return null;
            return MakeCard(product, local, "ProductTitle", "Description", "ImagePurpose", "Uri",
                (string)product["ProductType"]);
        }

        // Xbox search omits desktop Edge PWAs. Merge both feeds by rank without
        // changing the actual device family used for native package eligibility.
        private static async Task<T[]> SearchFeedsAsync<T>(Func<string, Task<T[]>> fetch, CancellationToken token)
        {
            if (Family != "Windows.Xbox") return await fetch(Family);
            var xbox = fetch(Family);
            var desktop = fetch("Windows.Desktop");
            try { await Task.WhenAll(xbox, desktop); }
            catch when (!token.IsCancellationRequested &&
                (xbox.Status == TaskStatus.RanToCompletion || desktop.Status == TaskStatus.RanToCompletion))
            {
                return await (xbox.Status == TaskStatus.RanToCompletion ? xbox : desktop);
            }
            token.ThrowIfCancellationRequested();
            var local = await xbox;
            var pc = await desktop;
            var merged = new List<T>(local.Length + pc.Length);
            for (int i = 0; i < Math.Max(local.Length, pc.Length); i++)
            {
                if (i < local.Length) merged.Add(local[i]);
                if (i < pc.Length) merged.Add(pc[i]);
            }
            return merged.ToArray();
        }

        internal static async Task<StorePreviewProduct[]> SearchAsync(string query, CancellationToken token)
        {
            var items = await SearchFeedsAsync(family => SearchProductsAsync(query, family, token), token);
            return items.GroupBy(item => item.Id, StringComparer.OrdinalIgnoreCase).Select(group => group.First()).ToArray();
        }

        private static async Task<StorePreviewProduct[]> SearchProductsAsync(string query, string family, CancellationToken token)
        {
            var json = await GetAsync("https://storeedgefd.dsx.mp.microsoft.com/v9.0/search?query=" +
                Uri.EscapeDataString(query) + "&market=" + Market + "&locale=" + Language + "&deviceFamily=" + family, token);
            var cards = json["Payload"]?["SearchResults"]?.OfType<JObject>()
                .Select(p => MakeCard(p, p, "Title", "LongDescription", "ImageType", "Url", (string)p["ProductFamilyName"]))
                .Where(p => p != null).GroupBy(p => p.Id).Select(g => g.First()).ToArray() ?? Array.Empty<StorePreviewProduct>();
            if (Family != "Windows.Xbox" || family != "Windows.Desktop") return cards;
            var web = await XboxProductsAsync(cards.Select(item => item.Id), false, token);
            return cards.Where(item => web.Contains(item.Id)).ToArray();
        }

        internal static async Task<string[]> SuggestionsAsync(string query, CancellationToken token)
        {
            var titles = await SearchFeedsAsync(family => SuggestTitlesAsync(query, family, token), token);
            return titles.Distinct(StringComparer.CurrentCultureIgnoreCase).Take(8).ToArray();
        }

        private static async Task<string[]> SuggestTitlesAsync(string query, string family, CancellationToken token)
        {
            var json = await GetAsync("https://displaycatalog.mp.microsoft.com/v7.0/productfamilies/autosuggest?market=" +
                Market + "&languages=" + Language + "&productFamilyNames=apps,games&platformDependencyName=" + family +
                "&query=" + Uri.EscapeDataString(query), token);
            var products = json["Results"]?.SelectMany(group => group["Products"]?.Children() ?? Enumerable.Empty<JToken>())
                .OfType<JObject>().ToArray() ?? Array.Empty<JObject>();
            if (Family == "Windows.Xbox" && family == "Windows.Desktop")
            {
                string Id(JObject item) => (string)item.GetValue("ProductId", StringComparison.OrdinalIgnoreCase) ??
                    (string)item.GetValue("BigId", StringComparison.OrdinalIgnoreCase) ??
                    (string)item.GetValue("Id", StringComparison.OrdinalIgnoreCase);
                var web = await XboxProductsAsync(products.Select(Id), false, token);
                products = products.Where(item => web.Contains(Id(item))).ToArray();
            }
            return products
                .Select(p => (string)p["Title"]).Where(title => !string.IsNullOrWhiteSpace(title))
                .Distinct(StringComparer.CurrentCultureIgnoreCase).Take(8).ToArray() ?? Array.Empty<string>();
        }

        private static StorePreviewProduct MakeCard(JObject product, JObject local, string title, string description,
            string purpose, string url, string type)
        {
            string id = (string)product.GetValue("ProductId", StringComparison.OrdinalIgnoreCase), name = (string)local[title];
            if (string.IsNullOrEmpty(id) || string.IsNullOrWhiteSpace(name)) return null;
            var images = local.GetValue("Images", StringComparison.OrdinalIgnoreCase)?.OfType<JObject>().ToArray() ?? Array.Empty<JObject>();
            Uri Image(params string[] kinds)
            {
                foreach (string kind in kinds)
                {
                    string address = (string)images.FirstOrDefault(i => string.Equals((string)i[purpose], kind, StringComparison.OrdinalIgnoreCase))?[url];
                    var uri = ImageAddress(address);
                    if (uri != null) return uri;
                }
                return null;
            }
            var tile = ImageAddress((string)local["iconUrl"]) ?? Image("Tile", "Logo", "BoxArt") ?? new Uri("ms-appx:///Assets/Store/Store.png");
            var cover = Image("SuperHeroArt", "Hero", "Screenshot", "Poster") ?? ImageAddress((string)local["posterArtUrl"]) ?? tile;
            return new StorePreviewProduct(id.ToUpperInvariant(), name,
                type?.StartsWith("Game", StringComparison.OrdinalIgnoreCase) == true ? "Games" : "Apps",
                (string)local[description] ?? "", tile, cover)
            {
                Publisher = (string)local.GetValue("PublisherName", StringComparison.OrdinalIgnoreCase),
                Price = (string)local.GetValue("DisplayPrice", StringComparison.OrdinalIgnoreCase) ?? string.Empty,
                Screenshots = images.Where(i => string.Equals((string)i[purpose], "Screenshot", StringComparison.OrdinalIgnoreCase))
                    .Select(i => ImageAddress((string)i[url])).Where(uri => uri != null).Distinct().Take(8).ToArray()
            };
        }

        private static Uri ImageAddress(string address)
        {
            if (address?.StartsWith("//") == true) address = "https:" + address;
            return Uri.TryCreate(address, UriKind.Absolute, out var uri) && uri.Scheme == "https" ? uri : null;
        }

        private static async Task<JObject> GetAsync(string url, CancellationToken token)
        {
            using (var response = await Client.GetAsync(url, token))
            {
                response.EnsureSuccessStatusCode();
                return JObject.Parse(await response.Content.ReadAsStringAsync());
            }
        }

        // Desktop results require positive PWA evidence. Global rankings may also
        // contain native Xbox products. Never infer either from a title or URL.
        private static async Task<HashSet<string>> XboxProductsAsync(IEnumerable<string> ids, bool includeNative, CancellationToken token)
        {
            var allowed = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            var pending = ids.Where(id => !string.IsNullOrWhiteSpace(id)).Distinct(StringComparer.OrdinalIgnoreCase).ToArray();
            ulong.TryParse(AnalyticsInfo.VersionInfo.DeviceFamilyVersion, out ulong os);
            var architecture = Windows.ApplicationModel.Package.Current.Id.Architecture.ToString();
            const int batchSize = 24;
            for (int offset = 0; offset < pending.Length; offset += batchSize)
            {
                token.ThrowIfCancellationRequested();
                var batch = string.Join(",", pending.Skip(offset).Take(batchSize));
                var records = await ProductsAsync(batch, token);
                foreach (var product in records)
                {
                    var packages = product.SelectTokens("DisplaySkuAvailabilities[*].Sku.Properties.Packages[*]").OfType<JObject>();
                    if (product.SelectTokens("AppExtension.AppExtCategoryNames[*]").Any(IsEdgeExtension) ||
                        packages.Any(pkg => HasMarker(pkg) || (includeNative && Compatible(pkg, architecture, os))))
                        allowed.Add((string)product["ProductId"]);
                }
            }
            return allowed;
        }

        private static bool Compatible(JObject package, string architecture, ulong os) =>
            package["Architectures"]?.Values<string>().Any(a => string.Equals(a, architecture, StringComparison.OrdinalIgnoreCase) ||
                string.Equals(a, "neutral", StringComparison.OrdinalIgnoreCase)) == true &&
            package["PlatformDependencies"]?.Any(d => ((string)d["PlatformName"] == Family ||
                (string)d["PlatformName"] == "Windows.Universal") && ((ulong?)d["MinVersion"] ?? 0) <= os) == true;

        private const string EdgeMarker = "AppExtension-microsoft.store.edgePWA";

        internal static bool IsWebApp(JObject package) =>
            (bool?)package?["DesktopModeWebApp"] == true;

        private static bool HasMarker(JObject package) =>
            package.SelectTokens("Applications[*].Extensions[*]").Any(IsEdgeExtension);

        private static bool IsEdgeExtension(JToken value) => value.Type == JTokenType.String &&
            string.Equals((string)value, EdgeMarker, StringComparison.OrdinalIgnoreCase);

        internal static async Task<JObject> GetOfferAsync(JObject product, CancellationToken token)
        {
            JObject payload = null;
            try
            {
                using (var timeout = CancellationTokenSource.CreateLinkedTokenSource(token))
                {
                    timeout.CancelAfter(TimeSpan.FromSeconds(10));
                    var response = await GetAsync("https://storeedgefd.dsx.mp.microsoft.com/v9.0/products/" +
                        Uri.EscapeDataString((string)product["ProductId"]) + "?market=" + Market +
                        "&locale=" + Language + "&deviceFamily=Windows.Desktop", timeout.Token);
                    payload = response["Payload"] as JObject;
                }
            }
            catch (HttpRequestException) { /* DisplayCatalog can still identify individual packages. */ }
            catch (TaskCanceledException) when (!token.IsCancellationRequested) { }

            // In mixed products the marker belongs to a particular version.
            bool productOnly = payload?.SelectTokens("AppExtension.AppExtCategoryNames[*]").Any(IsEdgeExtension) == true &&
                !product.SelectTokens("DisplaySkuAvailabilities[*].Sku.Properties.Packages[*]").OfType<JObject>().Any(HasMarker);
            var selected = FindPackage(product, null, true, productOnly);
            if (selected == null || !(productOnly || HasMarker(selected))) return selected;

            var offer = (JObject)selected.DeepClone();
            offer["DesktopModeWebApp"] = true;
            string url = payload?["AppWebsiteUrl"]?.Type == JTokenType.String ? (string)payload["AppWebsiteUrl"] : null;
            if (Uri.TryCreate(url, UriKind.Absolute, out var uri) &&
                (uri.Scheme == Uri.UriSchemeHttps || uri.Scheme == Uri.UriSchemeHttp) &&
                uri.Host.Length > 0 && uri.UserInfo.Length == 0)
                offer["DesktopModeStartUri"] = uri.AbsoluteUri;
            return offer;
        }

        internal static JObject FindPackage(JObject product, string family = null, bool allowWeb = false, bool productOnly = false)
        {
            ulong.TryParse(AnalyticsInfo.VersionInfo.DeviceFamilyVersion, out ulong os);
            var architecture = Windows.ApplicationModel.Package.Current.Id.Architecture.ToString();
            return product["DisplaySkuAvailabilities"]?.OfType<JObject>()
                .Where(s => string.Equals((string)s["Sku"]?["SkuType"], "full", StringComparison.OrdinalIgnoreCase))
                .Where(s => s["Availabilities"]?.Any(a => (decimal?)a.SelectToken("OrderManagementData.Price.ListPrice") == 0 &&
                    a["Actions"]?.Values<string>().Contains("Fulfill") == true) == true)
                .SelectMany(s => s.SelectToken("Sku.Properties.Packages")?.OfType<JObject>() ?? Enumerable.Empty<JObject>())
                .Where(p => family == null || string.Equals((string)p["PackageFamilyName"], family, StringComparison.OrdinalIgnoreCase))
                .Where(p => new[] { "appx", "appxbundle", "msix", "msixbundle" }.Contains((string)p["PackageFormat"], StringComparer.OrdinalIgnoreCase))
                .Where(p => (allowWeb && (productOnly || HasMarker(p))) || Compatible(p, architecture, os))
                .Where(p => Guid.TryParse((string)p.SelectToken("FulfillmentData.WuCategoryId"), out _))
                .OrderByDescending(p => (ulong?)p["Version"] ?? 0).FirstOrDefault();
        }
    }
}
