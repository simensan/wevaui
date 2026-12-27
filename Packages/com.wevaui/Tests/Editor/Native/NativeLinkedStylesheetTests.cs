// <link rel="stylesheet"> on the core-backed WevaDocument: the core reads
// <style> and @import, the host fetches links -- from the TextAsset next to
// the document asset in the editor, from what the scene hook baked in a
// player, and from the core's asset reader under BasePath last. Inspector
// sheets come after the page's own, so a later declaration wins.
using System.Collections.Generic;
using NUnit.Framework;
using UnityEditor;
using UnityEngine;
using Weva.Native;

namespace Weva.Tests.EditorTests.Native
{
    public class NativeLinkedStylesheetTests
    {
        private const string FixtureDir = "Packages/com.wevaui/Tests/Editor/Native/Fixtures";

        private GameObject _go;
        private WevaDocument _host;

        [SetUp]
        public void Open()
        {
            _go = new GameObject("linked-under-test");
            _go.SetActive(false);
            _host = _go.AddComponent<WevaDocument>();
            _host.AutoInput = false;
        }

        [TearDown]
        public void Close()
        {
            Object.DestroyImmediate(_go);
        }

        private double BoxWidth()
        {
            _host.Document.Update(0);
            Assert.That(_host.Document.TryGetBounds(_host.Document.Query("#box"), out NativeBounds b), "#box is in the tree");
            return b.Width;
        }

        [TestCase(true)]
        [TestCase(false)]
        public void SeparateSheets_KeepTheirOwnImports(bool linked)
        {
            const string first = "#other{width:1px}";
            const string second = "@import 'imported.css'; #markup{width:55px}";
            _host.SystemFontFallback = false;
            _host.InlineHtml = (linked ? "<link rel=stylesheet href=first.css><link rel=stylesheet href=second.css>" : "") +
                "<style>#markup{width:99px}</style><div id=box></div><div id=markup></div>";
            _host.AssetReader = path => path == "imported.css" ? System.Text.Encoding.UTF8.GetBytes("#box{width:73px}") : null;
            if (linked) _host.BakeLinkedStylesheets(href => href == "first.css" ? first : second);
            else _host.StylesheetAssets = new[] { new TextAsset(first), new TextAsset(second) };
            _go.SetActive(true);
            Assert.That(_host.Document, Is.Not.Null, _host.LastError);
            Assert.That(BoxWidth(), Is.EqualTo(73).Within(0.01));
            Assert.That(_host.Document.TryGetBounds(_host.Document.Query("#markup"), out NativeBounds markup));
            Assert.That(markup.Width, Is.EqualTo(99), "markup sheets remain after the host's sheets");
        }

        [Test]
        public void SeparateSheets_AnUnfinishedCommentCannotSwallowTheNextSheet()
        {
            _host.SystemFontFallback = false;
            _host.InlineHtml = "<div id=box></div>";
            _host.StylesheetAssets = new[] { new TextAsset("/* unfinished"), new TextAsset("#box{width:83px}") };
            _go.SetActive(true);
            Assert.That(_host.Document, Is.Not.Null, _host.LastError);
            Assert.That(BoxWidth(), Is.EqualTo(83).Within(0.01));
        }

        [Test]
        public void LinkedReader_ReceivesTheCoreResolvedPath()
        {
            _host.SystemFontFallback = false;
            _host.BasePath = "bundle://ui";
            _host.InlineHtml = "<link rel=stylesheet href=theme.css><div id=box></div>";
            var paths = new List<string>();
            _host.AssetReader = path =>
            {
                paths.Add(path);
                return System.Text.Encoding.UTF8.GetBytes("#box{width:87px}");
            };
            _go.SetActive(true);
            Assert.That(BoxWidth(), Is.EqualTo(87).Within(0.01));
            Assert.That(paths, Does.Contain("bundle://ui/theme.css"));
            Assert.That(paths, Does.Not.Contain("theme.css"));
        }

        [Test]
        public void Reload_ClearsAnEarlierBasePath()
        {
            _host.SystemFontFallback = false;
            _host.InlineHtml = "<div id=box></div>";
            _host.BasePath = "old/path";
            _go.SetActive(true);
            _host.BasePath = "";
            _host.Reload();
            Assert.That(_host.Document.BasePath, Is.Empty);
        }

        [TestCase(false)]
        [TestCase(true)]
        public void LinkedSheets_KeepTheirAssetAndImportOrigins(bool baked)
        {
            const string css = "@import 'nested/layout.css'; #box{background-image:var(--icon);height:20px}";
            _host.SystemFontFallback = false;
            _host.BasePath = "bundle://ui";
            _host.InlineHtml = "<link rel=stylesheet href='styles/theme.css'>" +
                "<style>:root{--icon:url(icon.png)}</style><div id=box></div>";
            var paths = new List<string>();
            _host.AssetReader = path =>
            {
                paths.Add(path);
                string content = path == "bundle://ui/styles/theme.css" ? css :
                    path == "bundle://ui/styles/nested/layout.css" ? "#box{width:87px}" : null;
                return content == null ? null : System.Text.Encoding.UTF8.GetBytes(content);
            };
            if (baked) _host.BakeLinkedStylesheets(href => css);
            _go.SetActive(true);
            Assert.That(_host.Document, Is.Not.Null, _host.LastError);
            Assert.That(BoxWidth(), Is.EqualTo(87));
            Assert.That(paths, Does.Contain("bundle://ui/styles/nested/layout.css"));
            Assert.That(paths, Does.Contain("bundle://ui/styles/icon.png"));
            Assert.That(paths, Does.Not.Contain("bundle://ui/icon.png"));
        }

        [TestCase(false, false)]
        [TestCase(true, false)]
        [TestCase(false, true)]
        [TestCase(true, true)]
        public void RelativeFileBase_IsAppliedOnce(bool fontSource, bool resetReader)
        {
            string directory = ".utmp/stylesheet-reader-å海-" + System.Guid.NewGuid().ToString("N");
            System.IO.Directory.CreateDirectory(directory);
            string cssFile = directory + "/theme.css", fontFile = directory + "/font.bin";
            byte[] fontBytes = { 1, 2, 3, 4 };
            System.IO.File.WriteAllText(cssFile, "#box{width:89px}");
            System.IO.File.WriteAllBytes(fontFile, fontBytes);
            try
            {
                using (var doc = new NativeDocument(300, 100))
                {
                    doc.SetBasePath(directory);
                    if (resetReader)
                    {
                        doc.AssetReader = path => null;
                        doc.AssetReader = null;
                    }
                    doc.LoadHtml("<div id=box></div>");
                    doc.SetCss("@import 'theme.css'; @font-face{font-family:Probe;src:url(font.bin)}");
                    if (fontSource)
                    {
                        var face = doc.FontFaces()[0];
                        Assert.That(doc.AssetReader(face.Item2), Is.EqualTo(fontBytes), "font paths from the ABI are already resolved");
                    }
                    else
                    {
                        doc.Update(0);
                        Assert.That(doc.TryGetBounds(doc.Query("#box"), out NativeBounds bounds));
                        Assert.That(bounds.Width, Is.EqualTo(89), "the core resolved the import before calling the reader");
                    }
                }
            }
            finally
            {
                System.IO.File.Delete(cssFile);
                System.IO.File.Delete(fontFile);
                System.IO.Directory.Delete(directory);
            }
        }

        [Test]
        public void LinkedHrefs_ReadsEveryStylesheetLink_InDocumentOrder()
        {
            var hrefs = WevaDocument.LinkedHrefs(
                "<link rel=\"stylesheet\" href=\"a.css\">" +
                "<LINK HREF='b.css' REL='stylesheet' />" +
                "<link rel=\"icon\" href=\"favicon.png\">" +
                "<link rel=\"preload stylesheet\" href=c.css>" +
                "<link href=\"nrel.css\">" +
                "<link rel=\"stylesheet\">");
            Assert.That(hrefs, Is.EqualTo(new[] { "a.css", "b.css", "c.css" }));
            Assert.That(WevaDocument.LinkedHrefs(null), Is.Empty);
            Assert.That(WevaDocument.LinkedHrefs("<body>no links</body>"), Is.Empty);
        }

        [Test]
        public void Editor_ResolvesTheLinkNextToTheDocumentAsset()
        {
            var html = AssetDatabase.LoadAssetAtPath<TextAsset>(FixtureDir + "/linked.html");
            Assume.That(html, Is.Not.Null, "the fixture imported");
            _host.DocumentAsset = html;
            _go.SetActive(true);
            Assume.That(_host.Document, Is.Not.Null, _host.LastError);
            Assert.That(_host.LinkedStylesheetHrefs, Is.EqualTo(new[] { "linked.css" }));
            Assert.That(BoxWidth(), Is.EqualTo(123).Within(0.01), "linked.css applied");
            Assert.That(_host.Document.BasePath, Is.EqualTo(FixtureDir), "url() and @import resolve next to the asset by default");
        }

        // Expectations recorded by check_linked_stylesheets_chrome.cjs. Link
        // discovery must share HTML parsing with the document, including inert
        // template contents, raw text, character references and real attributes.
        [TestCase("<!-- <link rel=stylesheet href=comment.css> -->", null)]
        [TestCase("<script>'<link rel=stylesheet href=script.css>'</script>", null)]
        [TestCase("<textarea><link rel=stylesheet href=textarea.css></textarea>", null)]
        [TestCase("<template><link rel=stylesheet href=template.css></template>", null)]
        [TestCase("<link rel=stylesheet data-href=data.css>", null)]
        [TestCase("<link data-rel=stylesheet href=data.css>", null)]
        [TestCase("<link title='a>b' rel=stylesheet href=real.css>", "real.css")]
        [TestCase("<link rel='style&#x73;heet' href='theme&amp;mode.css'>", "theme&mode.css")]
        [TestCase("<link rel='alternate\fSTYLESHEET' href=real.css>", "real.css")]
        [TestCase("<link rel=stylesheet href=first.css href=second.css>", "first.css")]
        public void LinkedHrefs_UsesTheParsedDocument(string html, string expected)
        {
            Assert.That(WevaDocument.LinkedHrefs(html),
                Is.EqualTo(expected == null ? new string[0] : new[] { expected }));
        }

        [Test]
        public void ReloadAndBake_UseTheSameParsedLinks()
        {
            _host.InlineHtml = "<!-- <link rel=stylesheet href=missing.css> -->" +
                "<template><link rel=stylesheet href=unused.css></template>" +
                "<link rel=stylesheet href='theme&amp;mode.css'><div id=box></div>";
            var requested = new List<string>();
            Assert.That(_host.BakeLinkedStylesheets(href =>
            {
                requested.Add(href);
                return "#box{width:73px}";
            }), Is.EqualTo(1));
            Assert.That(requested, Is.EqualTo(new[] { "theme&mode.css" }));
            _go.SetActive(true);
            Assert.That(_host.Document, Is.Not.Null, _host.LastError);
            Assert.That(_host.LinkedStylesheetHrefs, Is.EqualTo(requested));
            Assert.That(BoxWidth(), Is.EqualTo(73).Within(0.01));
        }

        [Test]
        public void Player_UsesTheBakedSheet_WhenThereIsNoAssetPath()
        {
            var html = new TextAsset("<link rel=\"stylesheet\" href=\"theme.css\"><body><div id=\"box\">x</div></body>");
            _host.DocumentAsset = html;
            int baked = _host.BakeLinkedStylesheets(href => href == "theme.css" ? "body{margin:0}#box{width:77px}" : null);
            Assert.That(baked, Is.EqualTo(1));
            _go.SetActive(true);
            Assume.That(_host.Document, Is.Not.Null, _host.LastError);
            Assert.That(BoxWidth(), Is.EqualTo(77).Within(0.01), "the baked text applied: an in-memory asset has no editor path");
        }

        [TestCase("linked")]
        [TestCase("markup")]
        [TestCase("inspector")]
        [TestCase("inline")]
        public void Player_BakesNestedImports_WithConditionsCyclesAndRebasedPaths(string source)
        {
            _host.SystemFontFallback = false;
            _host.BasePath = "bundle://ui";
            _host.InlineHtml = (source == "markup" ? "<style>@import 'styles/theme.css';</style>" :
                source == "linked" ? "<link rel=stylesheet href='styles/theme.css'>" : "") +
                "<div id=box></div>";
            if (source == "inspector") _host.StylesheetAssets = new[] { new TextAsset("@import 'styles/theme.css';") };
            if (source == "inline") _host.InlineCss = "@import 'styles/theme.css';";
            var files = new Dictionary<string, string>
            {
                ["styles/theme.css"] = "@import '../shared/part.css' screen and (min-width:200px);",
                ["shared/part.css"] = "@import 'deep.css'; @import '../styles/theme.css';",
                ["shared/deep.css"] = "#box{width:177px;background-image:url(icon.png)}"
            };
            var reads = new List<string>();
            Assert.That(_host.BakeLinkedStylesheets(href =>
            {
                reads.Add(href);
                return files.TryGetValue(href, out string css) ? css : null;
            }), Is.EqualTo(source == "linked" ? 1 : 0), "the return value still counts direct links");
            _host.AssetReader = path => null; // a player with no external files
            _go.SetActive(true);
            _host.PrepareForRenderViewport(640, 480);
            Assert.That(BoxWidth(), Is.EqualTo(177).Within(0.01));
            Assert.That(reads, Is.EquivalentTo(files.Keys), "only CSS imports are read during baking");
            _host.BasePath = "another-bundle://ui";
            _host.Reload();
            Assert.That(BoxWidth(), Is.EqualTo(177).Within(0.01), "baked dependencies resolve under the current base");
        }

        [Test]
        public void Player_RebakeUpdatesAnImportedSheet_WhenTheLinkedRootIsUnchanged()
        {
            _host.SystemFontFallback = false;
            _host.InlineHtml = "<link rel=stylesheet href=theme.css><div id=box></div>";
            string imported = "#box{width:77px}";
            string Read(string href) => href == "theme.css" ? "@import 'child.css';" : href == "child.css" ? imported : null;
            _host.BakeLinkedStylesheets(Read);
            _host.AssetReader = path => null;
            _go.SetActive(true);
            Assert.That(BoxWidth(), Is.EqualTo(77).Within(0.01));
            imported = "#box{width:123px}";
            _host.BakeLinkedStylesheets(Read);
            _host.Reload();
            Assert.That(BoxWidth(), Is.EqualTo(123).Within(0.01));
        }

        [Test]
        public void Editor_UsesAndBakesLiveCssUnderAnAbsoluteBasePath()
        {
            _host.SystemFontFallback = false;
            _host.BasePath = System.IO.Path.GetFullPath(FixtureDir);
            _host.InlineHtml = "<link rel=stylesheet href='./nested/../linked.css'><div id=box></div>";
            _host.BakeLinkedStylesheets(href => "#box{width:77px}");
            _host.AssetReader = path => null;
            _go.SetActive(true);
            Assert.That(BoxWidth(), Is.EqualTo(123).Within(0.01), "the live file takes precedence over an old bake");
            Assert.That(Weva.EditorTools.Documents.WevaDocumentLinkBaker.Bake(_host), Is.EqualTo(1));
            Assert.That(_host.BakedLinkedStylesheets.Css[0], Does.Contain("width: 123px"));
        }

        [Test]
        public void Prefab_RebakesAnImportedEdit_AndCarriesItWithoutFiles()
        {
            string stem = "WevaBakeReview-" + System.Guid.NewGuid().ToString("N");
            string htmlPath = "Assets/" + stem + ".html", cssPath = "Assets/" + stem + ".css";
            string childPath = "Assets/" + stem + "-child.css", prefabPath = "Assets/" + stem + ".prefab";
            string html = "<link rel=stylesheet href='" + stem + ".css'><div id=box></div>";
            GameObject instance = null;
            TextAsset memoryHtml = null;
            try
            {
                System.IO.File.WriteAllText(htmlPath, html);
                System.IO.File.WriteAllText(cssPath, "@import './" + stem + "-child.css';");
                System.IO.File.WriteAllText(childPath, "body{margin:0}#box{width:77px;height:20px;background:#0f0}");
                foreach (string path in new[] { htmlPath, cssPath, childPath }) AssetDatabase.ImportAsset(path);
                _host.DocumentAsset = AssetDatabase.LoadAssetAtPath<TextAsset>(htmlPath);
                _host.SystemFontFallback = false;
                PrefabUtility.SaveAsPrefabAsset(_go, prefabPath);
                string[] prefabs = { prefabPath };
                Assert.That(Weva.EditorTools.Documents.WevaDocumentLinkBaker.BakePrefabs(prefabs), Is.EqualTo(1));
                Assert.That(Weva.EditorTools.Documents.WevaDocumentLinkBaker.BakePrefabs(prefabs), Is.EqualTo(0));
                System.IO.File.WriteAllText(childPath, "body{margin:0}#box{width:123px;height:20px;background:#0f0}");
                AssetDatabase.ImportAsset(childPath, ImportAssetOptions.ForceUpdate);
                Assert.That(Weva.EditorTools.Documents.WevaDocumentLinkBaker.BakePrefabs(prefabs), Is.EqualTo(1), "only the imported file changed");
                Assert.That(Weva.EditorTools.Documents.WevaDocumentLinkBaker.BakePrefabs(prefabs), Is.EqualTo(0));
                instance = Object.Instantiate(AssetDatabase.LoadAssetAtPath<GameObject>(prefabPath));
                var host = instance.GetComponent<WevaDocument>();
                memoryHtml = new TextAsset(html);
                host.DocumentAsset = memoryHtml;
                host.AssetReader = path => null;
                instance.SetActive(true);
                host.PrepareForRenderViewport(256, 64);
                Assert.That(host.Document.TryGetBounds(host.Document.Query("#box"), out var bounds));
                Assert.That(bounds.Width, Is.EqualTo(123).Within(0.01), "the serialized prefab imports reach a fileless instance");
                using (var renderer = new NativeDocumentRenderer())
                {
                    Texture2D image = renderer.RenderToTexture(host.Document, 256, 64, Color.black);
                    try
                    {
                        Color32 inside = image.GetPixel(10, 53), outside = image.GetPixel(140, 53);
                        Assert.That(inside.g, Is.GreaterThan(245));
                        Assert.That(outside.g, Is.LessThan(10));
                        string dump = System.Environment.GetEnvironmentVariable("WEVA_BAKED_IMPORTS_DUMP");
                        if (!string.IsNullOrEmpty(dump))
                        {
                            System.IO.Directory.CreateDirectory(dump);
                            System.IO.File.WriteAllBytes(System.IO.Path.Combine(dump, "prefab.png"), image.EncodeToPNG());
                        }
                    }
                    finally { Object.DestroyImmediate(image); }
                }
            }
            finally
            {
                if (instance != null) Object.DestroyImmediate(instance);
                if (memoryHtml != null) Object.DestroyImmediate(memoryHtml);
                foreach (string path in new[] { prefabPath, htmlPath, cssPath, childPath })
                    if (!AssetDatabase.DeleteAsset(path) && System.IO.File.Exists(path)) System.IO.File.Delete(path);
            }
        }

        [Test]
        public void AssetReader_IsTheLastResort_AndAMissingLinkWarnsOnce()
        {
            var html = new TextAsset("<link rel=\"stylesheet\" href=\"disk.css\"><body><div id=\"box\">x</div></body>");
            _host.DocumentAsset = html;
            _go.SetActive(true);
            Assume.That(_host.Document, Is.Not.Null, _host.LastError);
            UnityEngine.TestTools.LogAssert.Expect(LogType.Warning, new System.Text.RegularExpressions.Regex("linked stylesheet 'disk.css' not found"));
            _host.Reload();
            _host.Document.AssetReader = path => path == "disk.css" ? System.Text.Encoding.UTF8.GetBytes("body{margin:0}#box{width:55px}") : null;
            _host.Reload();
            Assert.That(BoxWidth(), Is.EqualTo(55).Within(0.01), "the core's asset reader served the sheet");
        }

        // A document on a prefab never passes through the scene hook; the
        // build's preprocess step bakes every prefab document instead, and only
        // saves a prefab whose bake changed.
        [Test]
        public void Prefab_IsBakedBeforeABuild_AndOnlyWhenItChanged()
        {
            const string path = FixtureDir + "/tmp-linked.prefab";
            var html = AssetDatabase.LoadAssetAtPath<TextAsset>(FixtureDir + "/linked.html");
            Assume.That(html, Is.Not.Null);
            _host.DocumentAsset = html;
            var prefab = PrefabUtility.SaveAsPrefabAsset(_go, path);
            try
            {
                Assume.That(prefab, Is.Not.Null, "the fixture prefab saved");
                Assert.That(prefab.GetComponent<WevaDocument>().BakedLinkedStylesheets.Hrefs, Is.Null.Or.Empty, "nothing baked yet");
                int baked = Weva.EditorTools.Documents.WevaDocumentLinkBaker.BakePrefabs(new[] { path });
                Assert.That(baked, Is.GreaterThanOrEqualTo(1), "the prefab document was baked");
                var reloaded = AssetDatabase.LoadAssetAtPath<GameObject>(path).GetComponent<WevaDocument>();
                var bake = reloaded.BakedLinkedStylesheets;
                Assert.That(bake.Hrefs, Is.EqualTo(new[] { "linked.css" }));
                Assert.That(bake.Css[0], Does.Contain("width: 123px"));
                Assert.That(Weva.EditorTools.Documents.WevaDocumentLinkBaker.BakePrefabs(new[] { path }), Is.EqualTo(0), "a bake that is already current changes nothing");
            }
            finally
            {
                AssetDatabase.DeleteAsset(path);
            }
        }

        [Test]
        public void PrefabSearch_FindsOnlyThoseWithADocument()
        {
            const string with = FixtureDir + "/tmp-document.prefab", without = FixtureDir + "/tmp-plain.prefab", nested = FixtureDir + "/tmp-nested.prefab";
            var plain = new GameObject("plain");
            var parent = new GameObject("parent");
            try
            {
                var prefab = PrefabUtility.SaveAsPrefabAsset(_go, with);
                PrefabUtility.SaveAsPrefabAsset(plain, without);
                ((GameObject)PrefabUtility.InstantiatePrefab(prefab)).transform.SetParent(parent.transform);
                PrefabUtility.SaveAsPrefabAsset(parent, nested);
                var found = Weva.EditorTools.Documents.WevaDocumentLinkBaker.DocumentPrefabs();
                Assert.That(found, Does.Contain(with));
                Assert.That(found, Does.Contain(nested), "a document in a prefab in a prefab");
                Assert.That(found, Does.Not.Contain(without));
            }
            finally
            {
                Object.DestroyImmediate(plain);
                Object.DestroyImmediate(parent);
                foreach (string path in new[] { nested, with, without }) AssetDatabase.DeleteAsset(path);
            }
        }

        [Test]
        public void InspectorSheets_ComeAfterThePagesOwn_SoTheyWin()
        {
            var html = AssetDatabase.LoadAssetAtPath<TextAsset>(FixtureDir + "/linked.html");
            Assume.That(html, Is.Not.Null);
            _host.DocumentAsset = html;
            _host.StylesheetAssets = new[] { new TextAsset("#box{width:200px}") };
            _go.SetActive(true);
            Assume.That(_host.Document, Is.Not.Null, _host.LastError);
            Assert.That(BoxWidth(), Is.EqualTo(200).Within(0.01));
        }
    }
}
