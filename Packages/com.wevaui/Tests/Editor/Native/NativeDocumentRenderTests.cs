// The render adapter for the shared core: the draw list the core publishes
// becomes meshes and textures, and drawing them offscreen puts the page's
// pixels where the core laid them out. These tests need a graphics device
// (run the editor without -nographics).
using System.Collections.Generic;
using System.IO;
using NUnit.Framework;
using UnityEngine;
using Weva.Native;

namespace Weva.Tests.EditorTests.Native
{
    public class NativeDocumentRenderTests
    {
        private static bool HasGraphics => SystemInfo.graphicsDeviceType != UnityEngine.Rendering.GraphicsDeviceType.Null;

        private static Color32 PageTopDown(Texture2D t, int x, int yFromTop) => t.GetPixel(x, t.height - 1 - yFromTop);

        private static bool Near(Color32 a, Color32 b, int tolerance = 6)
        {
            return Mathf.Abs(a.r - b.r) <= tolerance && Mathf.Abs(a.g - b.g) <= tolerance && Mathf.Abs(a.b - b.b) <= tolerance;
        }

        [Test]
        public void ReusingRendererAcrossDocuments_RefreshesGeometryAndTextures()
        {
            Assume.That(HasGraphics, "a graphics device is required");
            using var first = new NativeDocument(40, 40);
            using var second = new NativeDocument(40, 40);
            using var renderer = new NativeDocumentRenderer();
            first.LoadHtml("<div></div>");
            second.LoadHtml("<div></div>");
            first.SetCss("body{margin:0}div{width:40px;height:40px;background:linear-gradient(red,red)}");
            second.SetCss("body{margin:0}div{width:40px;height:40px;background:linear-gradient(blue,blue)}");
            first.Update(0);
            second.Update(0);
            Assert.That(first.DrawSerial, Is.EqualTo(second.DrawSerial), "serials are document-local");
            foreach (var doc in new[] { first, second, first })
            {
                Texture2D image = renderer.RenderToTexture(doc, 40, 40, Color.white);
                try
                {
                    Color32 expected = doc == first ? new Color32(255, 0, 0, 255) : new Color32(0, 0, 255, 255);
                    string directory = System.Environment.GetEnvironmentVariable("WEVA_AUDIT_RENDER_OUT");
                    if (!string.IsNullOrEmpty(directory))
                    {
                        Directory.CreateDirectory(directory);
                        File.WriteAllBytes(Path.Combine(directory, doc == first ? "first.png" : "second.png"), image.EncodeToPNG());
                    }
                    Assert.That(Near(PageTopDown(image, 20, 20), expected), "document switch must replace cached textures");
                    Assert.That(renderer.Sync(doc), Is.False, "same-document idle reuse remains cached");
                }
                finally { Object.DestroyImmediate(image); }
            }
        }

        [Test]
        public void Shader_IsAvailable()
        {
            using (var renderer = new NativeDocumentRenderer())
            {
                Assert.That(renderer.IsReady, "Hidden/Weva/NativeMesh loads from the package's Resources");
            }
        }

        [TestCase("")]
        [TestCase("mix-blend-mode:multiply;")]
        public void TextureReplacement_ReleasesRetiredTexturesAndMaterials(string blend)
        {
            Assume.That(HasGraphics, "a graphics device is required");
            using var doc = new NativeDocument(40, 40);
            using var renderer = new NativeDocumentRenderer();
            for (int step = 0; step < 24; ++step)
            {
                // Resizing invalidates raster textures; reload also replaces the
                // DOM while the renderer and native document remain alive.
                if (step % 4 == 0) doc.LoadHtml("<div></div>");
                doc.SetViewport(40 + step % 2, 40);
                int red = 32 + step * 8;
                doc.SetCss("body{margin:0}div{width:40px;height:40px;" + blend +
                    "background:linear-gradient(rgb(" + red + ",64,128),rgb(" + red + ",64,128))}");
                doc.Update(0);
                Texture2D image = renderer.RenderToTexture(doc, 40, 40, Color.white);
                try
                {
                    Assert.That(Near(PageTopDown(image, 20, 20), new Color32((byte)red, 64, 128, 255)),
                        "replacement pixels at step " + step);
                    Assert.That(renderer.TextureCount, Is.EqualTo(1), "only the published gradient remains");
                    // Blend variants clone a normal base material for this texture.
                    Assert.That(renderer.MaterialCount, Is.EqualTo(blend.Length == 0 ? 1 : 2),
                        "retired texture materials must not accumulate");
                    Assert.That(renderer.Sync(doc), Is.False, "settled replacement reuses its uploads");
                }
                finally { Object.DestroyImmediate(image); }
            }
            renderer.Dispose();
            Assert.That(renderer.TextureCount, Is.Zero);
            Assert.That(renderer.MaterialCount, Is.Zero);
        }

        [TestCase("background:linear-gradient(red,blue)")]
        [TestCase("background:linear-gradient(red,blue);mix-blend-mode:multiply")]
        [TestCase("background:rgba(255,0,0,0.2);backdrop-filter:blur(3px)")]
        public void PreparedMaterials_MatchLazyRenderingAndAreReused(string style)
        {
            Assume.That(HasGraphics, "a graphics device is required");
            using var doc = new NativeDocument(64, 64);
            using var prepared = new NativeDocumentRenderer();
            using var lazy = new NativeDocumentRenderer();
            doc.LoadHtml("<body><div></div></body>");
            doc.SetCss("body{margin:0;background:linear-gradient(white,black)}div{width:48px;height:48px;" + style + "}");
            doc.Update(0);
            prepared.Sync(doc);
            Assert.That(prepared.MaterialCount, Is.Zero, "normal sync remains lazy");
            prepared.PrepareMaterials();
            int count = prepared.MaterialCount;
            Assert.That(count, Is.GreaterThan(0));
            if (style.Contains("backdrop-filter")) Assert.That(prepared.BackdropDraws, Is.EqualTo(1));
            prepared.PrepareMaterials();
            Assert.That(prepared.MaterialCount, Is.EqualTo(count));
            Texture2D actual = null, expected = null;
            try
            {
                actual = prepared.RenderToTexture(doc, 64, 64, Color.black);
                expected = lazy.RenderToTexture(doc, 64, 64, Color.black);
                Assert.That(actual.GetPixels32(), Is.EqualTo(expected.GetPixels32()));
                Assert.That(prepared.MaterialCount, Is.EqualTo(count), "drawing creates no further materials");
            }
            finally
            {
                if (actual != null) Object.DestroyImmediate(actual);
                if (expected != null) Object.DestroyImmediate(expected);
            }
            prepared.Dispose();
            Assert.That(prepared.MaterialCount, Is.Zero);
        }

        [Test]
        public void Sync_BuildsBatchesOnlyWhenTheDrawListChanges()
        {
            using (var doc = new NativeDocument(200, 100))
            using (var renderer = new NativeDocumentRenderer())
            {
                doc.LoadHtml("<body><div id=a></div><div id=b></div></body>");
                doc.SetCss("body{margin:0}#a{width:50px;height:20px;background:#f00}#b{width:50px;height:20px;background:#00f}");
                doc.Update(0);
                Assert.That(renderer.Sync(doc), "first sync builds");
                Assert.That(renderer.BatchCount, Is.GreaterThan(0));
                Assert.That(renderer.TrianglesUploaded, Is.GreaterThanOrEqualTo(4), "two boxes are at least four triangles");
                Assert.That(renderer.Sync(doc), Is.False, "nothing changed");
                doc.SetCss("body{margin:0}#a{width:50px;height:20px;background:#0f0}#b{width:50px;height:20px;background:#00f}");
                doc.Update(0);
                Assert.That(renderer.Sync(doc), "a new draw list rebuilds");
            }
        }

        [Test]
        public void Render_LargeMergedMeshKeepsVertexChannelsAnd32BitIndices()
        {
            Assume.That(HasGraphics, "a graphics device is required");
            using var doc = new NativeDocument(8, 8);
            using var renderer = new NativeDocumentRenderer();
            var html = new System.Text.StringBuilder("<body>");
            for (int i = 0; i < 17000; ++i) html.Append("<div></div>");
            html.Append("</body>");
            doc.LoadHtml(html.ToString());
            doc.SetCss("html,body{margin:0}div{position:absolute;left:0;top:0;width:1px;height:1px;background:red}");
            doc.Update(0);
            renderer.Sync(doc);
            Assert.That(renderer.BatchCount, Is.EqualTo(1));
            Assert.That(renderer.TrianglesUploaded, Is.GreaterThan(32768), "merged quads exceed 16-bit vertex addressing");
            Texture2D image = renderer.RenderToTexture(doc, 8, 8, Color.black);
            try
            {
                Assert.That(Near(PageTopDown(image, 0, 0), new Color32(255, 0, 0, 255)), Is.True);
                Assert.That(Near(PageTopDown(image, 7, 7), new Color32(0, 0, 0, 255)), Is.True);
            }
            finally { Object.DestroyImmediate(image); }
        }

        [Test]
        public void Render_PooledMeshesSurviveSizeIndexWidthAndBackdropChanges()
        {
            Assume.That(HasGraphics, "a graphics device is required");
            Assert.That(System.Runtime.InteropServices.Marshal.SizeOf<weva_vertex>(), Is.EqualTo(32));
            using var doc = new NativeDocument(64, 64);
            using var renderer = new NativeDocumentRenderer();
            string large = "<body>" + string.Concat(System.Linq.Enumerable.Repeat("<div></div>", 17000)) + "</body>";
            // Repeated sizes deliberately force the two-frame mesh pool to move
            // from large to small and back, rather than retaining separate sizes.
            int[] sizes = { 17000, 1, 1, 0, 0, 17000, 17000, 1 };
            for (int step = 0; step < sizes.Length; ++step)
            {
                bool glass = sizes[step] == 0;
                doc.LoadHtml(sizes[step] == 17000 ? large : "<body><div></div></body>");
                doc.SetCss("html,body{margin:0}body{background:linear-gradient(red,blue)}div{position:absolute;left:8px;top:8px;" +
                    (glass ? "width:40px;height:40px;background:rgba(255,255,255,0.2);backdrop-filter:blur(3px)" :
                        "width:8px;height:8px;background:" + (step % 2 == 0 ? "lime" : "red")) + "}");
                doc.Update(0);
                using var fresh = new NativeDocumentRenderer();
                Texture2D actual = null, expected = null;
                try
                {
                    actual = renderer.RenderToTexture(doc, 64, 64, Color.black);
                    expected = fresh.RenderToTexture(doc, 64, 64, Color.black);
                    Assert.That(actual.GetPixels32(), Is.EqualTo(expected.GetPixels32()), "pool phase " + step);
                    Assert.That(renderer.BackdropDraws, Is.EqualTo(glass ? 1 : 0));
                    string directory = System.Environment.GetEnvironmentVariable("WEVA_AUDIT_RENDER_OUT");
                    if (!string.IsNullOrEmpty(directory))
                    {
                        Directory.CreateDirectory(directory);
                        File.WriteAllBytes(Path.Combine(directory, "pool-" + step + ".png"), actual.EncodeToPNG());
                    }
                }
                finally
                {
                    if (actual != null) Object.DestroyImmediate(actual);
                    if (expected != null) Object.DestroyImmediate(expected);
                }
            }
        }

        [Test]
        public void Render_PutsABoxWhereTheCoreLaidItOut()
        {
            Assume.That(HasGraphics, "a graphics device is required");
            using (var doc = new NativeDocument(200, 100))
            using (var renderer = new NativeDocumentRenderer())
            {
                doc.LoadHtml("<body><div id=a></div></body>");
                doc.SetCss("body{margin:0}#a{width:80px;height:40px;background:#ff0000;margin:10px}");
                doc.Update(0);
                Assert.That(doc.TryGetBounds(doc.Query("#a"), out NativeBounds b));
                Assert.That(b.X, Is.EqualTo(10).Within(0.01));
                Assert.That(b.Y, Is.EqualTo(10).Within(0.01));

                Texture2D image = renderer.RenderToTexture(doc, 200, 100, Color.white);
                try
                {
                    Assert.That(image.width, Is.EqualTo(200));
                    Assert.That(image.height, Is.EqualTo(100));
                    var red = new Color32(255, 0, 0, 255);
                    var white = new Color32(255, 255, 255, 255);
                    Assert.That(Near(PageTopDown(image, 20, 20), red), "inside the box (20,20) is red: " + PageTopDown(image, 20, 20));
                    Assert.That(Near(PageTopDown(image, 85, 45), red), "inside the box near its far corner is red: " + PageTopDown(image, 85, 45));
                    Assert.That(Near(PageTopDown(image, 5, 5), white), "the margin is the page colour: " + PageTopDown(image, 5, 5));
                    Assert.That(Near(PageTopDown(image, 150, 80), white), "outside the box is the page colour: " + PageTopDown(image, 150, 80));
                    Assert.That(Near(PageTopDown(image, 20, 60), white), "below the box is the page colour (the page is the right way up): " + PageTopDown(image, 20, 60));
                }
                finally
                {
                    Object.DestroyImmediate(image);
                }
            }
        }

        // backdrop-filter reads the target: the core hands the host the shape and
        // the composed colour matrix, the host copies the target and draws the
        // shape over the copy. Orientation is exact on the offscreen path, so
        // the top half of the page is what the top-half element filters.
        [Test]
        public void Render_AppliesABackdropFilter_ToWhatIsBeneathIt()
        {
            Assume.That(HasGraphics, "a graphics device is required");
            using (var doc = new NativeDocument(200, 100))
            using (var renderer = new NativeDocumentRenderer())
            {
                doc.LoadHtml("<body><div id=top></div><div id=bottom></div><div id=glass></div></body>");
                doc.SetCss("body{margin:0}#top,#bottom,#glass{position:absolute;left:0;width:100%;height:50%}" +
                           "#top{top:0;background:#ff0000}#bottom{top:50%;background:#0000ff}#glass{top:0;backdrop-filter:invert(1)}");
                doc.Update(0);
                renderer.Sync(doc);
                Assert.That(renderer.BackdropDraws, Is.EqualTo(1), "the core published one backdrop-filter draw");
                Texture2D image = renderer.RenderToTexture(doc, 200, 100, Color.white);
                try
                {
                    Assert.That(Near(PageTopDown(image, 100, 25), new Color32(0, 255, 255, 255)), "the top half is the red beneath, inverted: " + PageTopDown(image, 100, 25));
                    Assert.That(Near(PageTopDown(image, 100, 75), new Color32(0, 0, 255, 255)), "the bottom half is untouched: " + PageTopDown(image, 100, 75));
                }
                finally
                {
                    Object.DestroyImmediate(image);
                }
            }
        }

        [TestCase("0", "1", 255)]
        [TestCase("0.25", "1", 191)]
        [TestCase("0.5", "1", 128)]
        [TestCase("1", "1", 0)]
        [TestCase("0.5", "0.5", 192)]
        public void Render_BackdropOpacity_PreservesDestination(string opacity, string filterOpacity, int expectedRed)
        {
            Assume.That(HasGraphics, "a graphics device is required");
            using var doc = new NativeDocument(200, 100);
            using var renderer = new NativeDocumentRenderer();
            doc.LoadHtml("<body><div id=glass></div></body>");
            doc.SetCss("html,body{margin:0;width:100%;height:100%;background:red}" +
                "#glass{position:absolute;left:40px;top:20px;width:80px;height:60px;" +
                "backdrop-filter:brightness(0) opacity(" + filterOpacity + ");opacity:" + opacity + "}");
            doc.Update(0);
            Texture2D image = renderer.RenderToTexture(doc, 200, 100, Color.clear);
            try
            {
                Color32 inside = PageTopDown(image, 80, 50);
                Assert.That(Near(inside, new Color32((byte)expectedRed, 0, 0, 255), 2), "Chrome source-over pixel: " + inside);
                Assert.That(inside.a, Is.EqualTo(255), "an opaque destination stays opaque");
                Assert.That(Near(PageTopDown(image, 10, 50), new Color32(255, 0, 0, 255)), "outside filter unchanged");
                string directory = System.Environment.GetEnvironmentVariable("WEVA_AUDIT_RENDER_OUT");
                if (!string.IsNullOrEmpty(directory))
                {
                    Directory.CreateDirectory(directory);
                    File.WriteAllBytes(Path.Combine(directory, "backdrop-" + opacity + "-" + filterOpacity + ".png"), image.EncodeToPNG());
                }
            }
            finally { Object.DestroyImmediate(image); }
        }

        [TestCase("#a,#b{background:black}#b{left:60px}", "<div id=a></div><div id=b></div>", 128,0,0)]
        [TestCase("#a{opacity:.5;background:black}", "<div id=a></div>", 192,0,0)]
        [TestCase("#a{backdrop-filter:brightness(0)}", "<div id=a></div>", 255,0,0)]
        [TestCase("#parent{backdrop-filter:brightness(0)}", "", 128,0,0)]
        [TestCase("#parent{backdrop-filter:brightness(0);background:blue}", "", 128,0,127)]
        [TestCase("#parent{background:blue}#a{backdrop-filter:brightness(0)}", "<div id=a></div>", 128,0,0)]
        [TestCase("#a{opacity:.5;backdrop-filter:brightness(0)}", "<div id=a></div>", 255,0,0)]
        public void Render_OpacityGroups_MatchChromeAndSurviveRetainedUpdate(string css, string html, int r, int g, int b)
        {
            Assume.That(HasGraphics, "a graphics device is required");
            using var doc = new NativeDocument(200, 120);
            using var renderer = new NativeDocumentRenderer();
            doc.LoadHtml("<body><div id=parent>" + html + "</div></body>");
            doc.SetCss("html,body{margin:0;width:100%;height:100%;background:red}" +
                "#parent{position:absolute;inset:0;opacity:.5}" +
                "#a,#b{position:absolute;left:40px;top:20px;width:80px;height:60px}" + css);
            for (int frame = 0; frame < 2; frame++)
            {
                doc.Update(0);
                Texture2D image = renderer.RenderToTexture(doc, 200, 120, Color.clear);
                try
                {
                    Color32 pixel = PageTopDown(image, 80, 50);
                    Assert.That(Near(pixel, new Color32((byte)r,(byte)g,(byte)b,255), 2), "Chrome group pixel: " + pixel);
                    Assert.That(pixel.a, Is.EqualTo(255));
                    string directory = System.Environment.GetEnvironmentVariable("WEVA_AUDIT_RENDER_OUT");
                    if (!string.IsNullOrEmpty(directory))
                    {
                        Directory.CreateDirectory(directory);
                        File.WriteAllBytes(Path.Combine(directory, "group-" + TestContext.CurrentContext.Test.ID + "-" + frame + ".png"), image.EncodeToPNG());
                    }
                }
                finally { Object.DestroyImmediate(image); }
            }
        }

        [Test]
        public void Render_BlursTheBackdrop_AcrossAnEdge()
        {
            Assume.That(HasGraphics, "a graphics device is required");
            using (var doc = new NativeDocument(200, 100))
            using (var renderer = new NativeDocumentRenderer())
            {
                doc.LoadHtml("<body><div id=left></div><div id=right></div><div id=glass></div></body>");
                doc.SetCss("body{margin:0}#left,#right,#glass{position:absolute;top:0;height:100%}" +
                           "#left{left:0;width:50%;background:#ff0000}#right{left:50%;width:50%;background:#0000ff}#glass{left:0;width:100%;backdrop-filter:blur(10px)}");
                doc.Update(0);
                Texture2D image = renderer.RenderToTexture(doc, 200, 100, Color.white);
                try
                {
                    Color32 nearLeft = PageTopDown(image, 96, 50), nearRight = PageTopDown(image, 104, 50), far = PageTopDown(image, 10, 50);
                    Assert.That(nearLeft.b, Is.GreaterThan(30), "blue bled into the red side of the edge: " + nearLeft);
                    Assert.That(nearRight.r, Is.GreaterThan(30), "red bled into the blue side: " + nearRight);
                    Assert.That(Near(far, new Color32(255, 0, 0, 255)), "far from the edge the red is untouched: " + far);
                }
                finally
                {
                    Object.DestroyImmediate(image);
                }
            }
        }

        [Test]
        public void Render_DrawsTextThroughTheAtlas()
        {
            Assume.That(HasGraphics, "a graphics device is required");
            Font font = Resources.Load<Font>("Fonts/Weva-Default");
            Assume.That(font, Is.Not.Null);
            Assume.That(UnityFontBackend.RasterizerAvailable);
            using (var doc = new NativeDocument(240, 60))
            using (var fonts = new UnityFontBackend())
            using (var renderer = new NativeDocumentRenderer())
            {
                fonts.Install(doc, fonts.Adopt(font));
                doc.LoadHtml("<body><p id=t>MMMM</p></body>");
                doc.SetCss("body{margin:0;background:#fff}p{margin:0;font-size:40px;color:#000}");
                doc.Update(0);
                Assert.That(doc.TryGetBounds(doc.Query("#t"), out NativeBounds b));
                Assert.That(b.Width, Is.GreaterThan(100));

                Texture2D image = renderer.RenderToTexture(doc, 240, 60, Color.white);
                try
                {
                    Assert.That(renderer.TextureCount, Is.GreaterThan(0), "the glyph atlas was uploaded");
                    int dark = 0;
                    for (int y = 0; y < (int)b.Height; y++)
                    {
                        for (int x = 0; x < (int)b.Width; x++)
                        {
                            Color32 c = PageTopDown(image, x, y);
                            if (c.r < 128 && c.g < 128 && c.b < 128) dark++;
                        }
                    }
                    Assert.That(dark, Is.GreaterThan(200), "the text's ink is on the page");
                    Assert.That(Near(PageTopDown(image, 230, 55), new Color32(255, 255, 255, 255)), "the corner stays the page colour");
                }
                finally
                {
                    Object.DestroyImmediate(image);
                }
            }
        }

        [Test]
        public void FontFace_LoadsThroughTheAssetReaderAndRegistersTheFamily()
        {
            Font font = Resources.Load<Font>("Fonts/Weva-Default");
            Assume.That(font, Is.Not.Null);
            using (var doc = new NativeDocument(400, 100))
            using (var fonts = new UnityFontBackend())
            {
                fonts.Install(doc, fonts.Adopt(font));
                doc.SetBasePath(Path.GetFullPath("Packages/com.wevaui/Runtime/Resources/Fonts"));
                doc.LoadHtml("<body><span id=t>Heavy words</span></body>");
                doc.SetCss("@font-face{font-family:Heavy;src:url(Weva-Default-Bold.ttf)}@font-face{font-family:Heavy;src:url(Weva-Default-Italic.ttf);font-style:italic}body{margin:0}#t{font-size:24px}");
                Assert.That(doc.FontFaces().Count, Is.EqualTo(2), "the core lists both rules");
                Assert.That(fonts.SyncCssFontFaces(doc), Is.EqualTo(1), "one family served");
                doc.Update(0);
                Assert.That(doc.TryGetBounds(doc.Query("#t"), out NativeBounds regular));

                doc.SetCss("@font-face{font-family:Heavy;src:url(Weva-Default-Bold.ttf)}@font-face{font-family:Heavy;src:url(Weva-Default-Italic.ttf);font-style:italic}body{margin:0}#t{font-size:24px;font-family:Heavy}");
                fonts.SyncCssFontFaces(doc);
                doc.Update(0);
                Assert.That(doc.TryGetBounds(doc.Query("#t"), out NativeBounds heavy));
                Assert.That(heavy.Width, Is.GreaterThan(regular.Width), "the bold @font-face file is wider than the UI face: " + heavy.Width + " vs " + regular.Width);
                Assert.That(fonts.FaceCount, Is.EqualTo(3), "the two files were adopted once each");
            }
        }

        // Renders each page named by WEVA_NATIVE_PARITY (";"-separated directories
        // holding <name>.html and <name>.css) at 1280x720 with the package's UI
        // face, writing unity.ppm and unity.png beside them for the render
        // comparison against the Godot host (compare_render.py's metric).
        [Test]
        public void Parity_RendersPagesForComparison()
        {
            string dirs = System.Environment.GetEnvironmentVariable("WEVA_NATIVE_PARITY");
            Assume.That(!string.IsNullOrEmpty(dirs), "WEVA_NATIVE_PARITY names the pages to render");
            Assume.That(HasGraphics, "a graphics device is required");
            Font font = Resources.Load<Font>("Fonts/Weva-Default");
            Font symbols = Resources.Load<Font>("Fonts/NotoSansSymbols2-Regular");
            foreach (string dir in dirs.Split(';'))
            {
                if (dir.Trim().Length == 0) continue;
                string name = Path.GetFileName(dir.TrimEnd('/', '\\'));
                string html = Path.Combine(dir, name + ".html");
                string css = Path.Combine(dir, name + ".css");
                Assert.That(File.Exists(html), html);
                using (var doc = new NativeDocument(1280, 720))
                using (var fonts = new UnityFontBackend())
                using (var renderer = new NativeDocumentRenderer())
                {
                    ulong face = fonts.Adopt(font);
                    // The chain a WevaDocument builds: the bundled symbol face,
                    // then the platform's fonts.
                    var chain = new List<ulong>();
                    if (symbols != null) chain.Add(fonts.Adopt(symbols));
                    foreach (string family in UnityFontBackend.SystemFallbackFonts)
                    {
                        ulong installed = fonts.AdoptInstalled(family);
                        if (installed != 0) chain.Add(installed);
                    }
                    if (chain.Count > 0) fonts.SetFallbacks(face, chain.ToArray());
                    fonts.Install(doc, face);
                    doc.SetBasePath(Path.GetFullPath(dir));
                    doc.LoadHtml(File.ReadAllText(html));
                    doc.SetCss(File.Exists(css) ? File.ReadAllText(css) : "");
                    int families = fonts.SyncCssFontFaces(doc);
                    fonts.SyncInstalledFamilies(doc);
                    doc.Update(0);
                    Texture2D image = renderer.RenderToTexture(doc, 1280, 720, Color.white);
                    try
                    {
                        WritePpm(image, Path.Combine(dir, "unity.ppm"));
                        File.WriteAllBytes(Path.Combine(dir, "unity.png"), image.EncodeToPNG());
                    }
                    finally
                    {
                        Object.DestroyImmediate(image);
                    }
                    TestContext.WriteLine(name + ": " + renderer.BatchCount + " batches, " + renderer.TrianglesUploaded + " triangles, " +
                                          renderer.TextureCount + " textures, " + renderer.DrawsSkipped + " draws skipped, " + families + " @font-face families" +
                                          (fonts.LastError != null ? ", last font error: " + fonts.LastError : ""));
                }
            }
        }

        /// <summary>Writes a PPM (P6) of a readback texture, top row first, for the render comparison tooling.</summary>
        public static void WritePpm(Texture2D image, string path)
        {
            var bytes = new byte[image.width * image.height * 3];
            int i = 0;
            for (int y = image.height - 1; y >= 0; y--)
            {
                for (int x = 0; x < image.width; x++)
                {
                    Color32 c = image.GetPixel(x, y);
                    bytes[i++] = c.r;
                    bytes[i++] = c.g;
                    bytes[i++] = c.b;
                }
            }
            using (var stream = new FileStream(path, FileMode.Create, FileAccess.Write))
            {
                byte[] header = System.Text.Encoding.ASCII.GetBytes("P6\n" + image.width + " " + image.height + "\n255\n");
                stream.Write(header, 0, header.Length);
                stream.Write(bytes, 0, bytes.Length);
            }
        }
    }
}
