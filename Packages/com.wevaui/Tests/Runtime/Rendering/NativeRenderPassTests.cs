// The URP pass draws what the core paints: a WevaDocument in front of a
// camera renders its draw list into the camera's target through
// UIBatchedRendererFeature / UIRenderGraphPass, documents stack in
// SortingOrder, a disabled document leaves the frame. Automated, unlike the
// on-demand capture in RenderGoldens: this is what says the pass works.
//
// Pixels are read from a camera.Render() into a RenderTexture. That path can
// come out vertically flipped relative to the Game view (see the memory on
// offscreen capture orientation), so every assertion here is about LEFT and
// RIGHT halves, never top and bottom.
#if WEVA_URP
using System.Collections;
using System.Collections.Generic;
using NUnit.Framework;
using UnityEngine;
using UnityEngine.Rendering.Universal;
using UnityEngine.TestTools;
using Weva.Rendering;
using Weva.Rendering.URP;

namespace Weva.Tests.Rendering {
    public class NativeRenderPassTests {
        const int Width = 320;
        const int Height = 200;
        const int SettleFrames = 3;

        GameObject camGo;
        Camera cam;
        RenderTexture rt;
        Texture2D tex;
        float projectRenderScale;

        [SetUp]
        public void SetUp() {
#if !UNITY_EDITOR
            string backend = System.Environment.GetEnvironmentVariable("WEVA_TEST_PLAYER_BACKEND");
#if ENABLE_IL2CPP
            if (backend == "mono") Assert.Fail("Expected Mono player, running IL2CPP.");
#else
            if (backend == "il2cpp") Assert.Fail("Expected IL2CPP player, running Mono.");
#endif
            if (System.Environment.GetEnvironmentVariable("WEVA_TEST_PLAYER_RELEASE") == "1")
                Assert.That(Debug.isDebugBuild, Is.False, "Expected a non-development player.");
#endif
            camGo = new GameObject("render-pass-camera") { tag = "MainCamera" };
            cam = camGo.AddComponent<Camera>();
            cam.clearFlags = CameraClearFlags.SolidColor;
            cam.backgroundColor = Color.black;
            rt = new RenderTexture(Width, Height, 24);
            tex = new Texture2D(Width, Height, TextureFormat.RGB24, false);
            if (UrpFeatureStatus.UrpActive) projectRenderScale = UniversalRenderPipeline.asset.renderScale;
        }

        [TearDown]
        public void TearDown() {
            if (UrpFeatureStatus.UrpActive) UniversalRenderPipeline.asset.renderScale = projectRenderScale;
            Object.Destroy(tex);
            Object.Destroy(rt);
            Object.Destroy(camGo);
        }

        WevaDocument NewDocument(string name, string html, string css, int order = 0) {
            var go = new GameObject(name);
            go.SetActive(false);
            var doc = go.AddComponent<WevaDocument>();
            doc.AutoInput = false;
            doc.InlineHtml = html;
            doc.InlineCss = css;
            doc.SortingOrder = order;
            doc.TargetCamera = cam;   // Capture() renders it into a texture
            go.SetActive(true);
            Assert.That(doc.Document, Is.Not.Null, name + ": " + doc.LastError);
            doc.PrepareForRenderViewport(Width, Height);
            return doc;
        }

        void Capture() {
            cam.targetTexture = rt;
            cam.aspect = (float)Width / Height;
            cam.Render();
            cam.Render();
            RenderTexture.active = rt;
            tex.ReadPixels(new Rect(0, 0, Width, Height), 0, 0);
            tex.Apply();
            RenderTexture.active = null;
            cam.targetTexture = null;
            // WEVA_RENDERPASS_DUMP=<dir>: every capture as a PNG, for a person.
            string dump = System.Environment.GetEnvironmentVariable("WEVA_RENDERPASS_DUMP");
            if (!string.IsNullOrEmpty(dump)) {
                System.IO.Directory.CreateDirectory(dump);
                System.IO.File.WriteAllBytes(System.IO.Path.Combine(dump, TestContext.CurrentContext.Test.Name + "-" + (captures++) + ".png"), tex.EncodeToPNG());
            }
        }
        int captures;

        [UnityTest]
        public IEnumerator HiddenPreparation_DoesNotDrawAndReusesTheDocumentOnShow() {
            Assume.That(UrpFeatureStatus.UrpActive, "the project renders with URP");
            var doc = NewDocument("prepared-doc", "<body><div id=panel></div></body>",
                "html,body{margin:0;background:transparent}#panel{position:absolute;inset:0;background:red}");
            var document = doc.Document;
            int generation = doc.Generation;
            try {
                doc.Visible = false;
                doc.PrepareRenderer();
                Assert.That(doc.Renderer.Sync(document), Is.False, "hidden preparation synchronized resources");
                for (int i = 0; i < SettleFrames; i++) yield return null;
                Capture();
                AssertColour(Band(0, Width), 0, 0, 0, "hidden prepared UI is absent");
                ulong serial = document.DrawSerial;
                doc.Visible = true;
                Capture();
                AssertColour(Band(0, Width), 1, 0, 0, "prepared UI appears");
                Assert.That(document.DrawSerial, Is.EqualTo(serial));
                doc.Visible = false;
                doc.Query("#panel").SetAttribute("style", "background:blue");
                doc.PrepareRenderer();
                Assert.That(doc.Renderer.Sync(document), Is.False, "changed hidden resources are synchronized");
                Capture();
                AssertColour(Band(0, Width), 0, 0, 0, "changed prepared UI stays hidden");
                doc.Visible = true;
                Capture();
                AssertColour(Band(0, Width), 0, 0, 1, "latest prepared data appears");
                Assert.That(doc.Document, Is.SameAs(document));
                Assert.That(doc.Generation, Is.EqualTo(generation));
            } finally {
                Object.Destroy(doc.gameObject);
            }
            yield return null;
        }

        // The dominant colour of a column band, averaged over the full height:
        // orientation-independent, and a text line or a stray edge cannot flip it.
        Color Band(int x0, int x1) {
            float r = 0, g = 0, b = 0;
            int n = 0;
            for (int x = x0; x < x1; x++) {
                for (int y = 0; y < Height; y++) {
                    Color c = tex.GetPixel(x, y);
                    r += c.r; g += c.g; b += c.b; n++;
                }
            }
            return new Color(r / n, g / n, b / n);
        }

        static void AssertColour(Color got, float r, float g, float b, string what) {
            Assert.That(got.r, Is.EqualTo(r).Within(0.12f), what + " red (" + got + ")");
            Assert.That(got.g, Is.EqualTo(g).Within(0.12f), what + " green (" + got + ")");
            Assert.That(got.b, Is.EqualTo(b).Within(0.12f), what + " blue (" + got + ")");
        }

        [UnityTest]
        public IEnumerator Pass_DrawsTheDocument_StacksBySortingOrder_AndDropsADisabledOne() {
            Assume.That(UrpFeatureStatus.UrpActive, "the project renders with URP");

            // Left half red, right half transparent: the camera's black shows through.
            var a = NewDocument("doc-a",
                "<body><div id=left></div></body>",
                "html,body{margin:0;background:transparent}#left{position:absolute;left:0;top:0;width:50%;height:100%;background:#ff0000}");
            for (int i = 0; i < SettleFrames; i++) yield return null;
            Capture();
            Assert.That(UrpFeatureStatus.BatchedFeatureRegistered, "after a render, the status says the feature is there");
            // Not asserted: whether a plain document goes straight to the
            // target is URP's call (the renderer asset, HDR, post-processing).
            // Logged so a reader knows which path the backdrop test contrasts.
            Debug.Log("Weva pass, plain document: back buffer target = " + UIRenderGraphPass.LastTargetWasBackBuffer);
            AssertColour(Band(20, 140), 1f, 0f, 0f, "the left half is the document's red");
            AssertColour(Band(180, 300), 0f, 0f, 0f, "the right half is the camera's clear colour");

            // A second document with a higher order paints over the first:
            // green over the left half, blue on the right.
            var b = NewDocument("doc-b",
                "<body><div id=l></div><div id=r></div></body>",
                "html,body{margin:0;background:transparent}#l{position:absolute;left:0;top:0;width:50%;height:100%;background:#00ff00}#r{position:absolute;left:50%;top:0;width:50%;height:100%;background:#0000ff}",
                order: 5);
            for (int i = 0; i < SettleFrames; i++) yield return null;
            Capture();
            AssertColour(Band(20, 140), 0f, 1f, 0f, "the higher order draws over the red");
            AssertColour(Band(180, 300), 0f, 0f, 1f, "and fills the right half");

            // A lower order goes beneath: put b under a and the left is red again.
            b.SortingOrder = -5;
            for (int i = 0; i < SettleFrames; i++) yield return null;
            Capture();
            AssertColour(Band(20, 140), 1f, 0f, 0f, "the lower order is beneath the red");
            AssertColour(Band(180, 300), 0f, 0f, 1f, "where the red is transparent the blue shows");

            // A disabled document leaves the frame; an enabled one returns.
            b.gameObject.SetActive(false);
            for (int i = 0; i < SettleFrames; i++) yield return null;
            Capture();
            AssertColour(Band(180, 300), 0f, 0f, 0f, "disabled: the blue is gone");
            b.gameObject.SetActive(true);
            b.PrepareForRenderViewport(Width, Height);
            for (int i = 0; i < SettleFrames; i++) yield return null;
            Capture();
            AssertColour(Band(180, 300), 0f, 0f, 1f, "enabled again: the blue is back");

            Object.Destroy(a.gameObject);
            Object.Destroy(b.gameObject);
            yield return null;
            Capture();
            AssertColour(Band(20, 140), 0f, 0f, 0f, "destroyed: nothing is drawn");
        }

        // A minimap or a portrait camera beside the game's.
        [UnityTest]
        public IEnumerator Pass_LeavesARenderTextureCameraAlone_UnlessItIsTheTarget() {
            var doc = NewDocument("doc-minimap", "<body><div id=panel></div></body>",
                "html,body{margin:0;background:transparent}#panel{position:absolute;inset:0;background:#ff0000}");
            doc.TargetCamera = null;
            // A size that neither the screen nor the texture has.
            doc.PrepareForRenderViewport(Width + 7, Height + 7);
            Capture();
            AssertColour(Band(0, Width), 0f, 0f, 0f, "the texture has no page in it");
            doc.Document.Update(0);
            Assert.That(doc.Query("#panel").Bounds.width, Is.EqualTo(Width + 7), "and the page kept its size");
            Assert.That(((Weva.Native.IUINativePaintSource)doc).DrawsFor(cam), Is.True, "a camera on the screen draws it");

            doc.TargetCamera = cam;
            Capture();
            AssertColour(Band(0, Width), 1f, 0f, 0f, "asked to, the camera draws it into its texture");
            Assert.That(doc.Query("#panel").Bounds.width, Is.EqualTo(Width));
            Object.Destroy(doc.gameObject);
            yield return null;
        }

        [UnityTest]
        public IEnumerator Pass_StaysInsideTheCamerasPartOfTheTarget() {
            var doc = NewDocument("doc-split", "<body><div id=l></div><div id=r></div></body>",
                "html,body{margin:0;background:transparent}#l,#r{position:absolute;top:0;width:50%;height:100%}#l{left:0;background:#ff0000}#r{left:50%;background:#0000ff}");
            for (int i = 0; i < SettleFrames; i++) yield return null;
            RenderTexture.active = rt;
            GL.Clear(true, true, Color.black);
            RenderTexture.active = null;
            cam.rect = new Rect(0, 0, 0.5f, 1);
            Capture();
            AssertColour(Band(10, 70), 1f, 0f, 0f, "the page's left half is in the camera's left half");
            AssertColour(Band(90, 150), 0f, 0f, 1f, "its right half beside it");
            AssertColour(Band(170, 310), 0f, 0f, 0f, "and nothing beyond the camera");
            Object.Destroy(doc.gameObject);
            yield return null;
        }

        [UnityTest]
        public IEnumerator Pass_FollowsAChange_WithoutAReload() {
            var doc = NewDocument("doc-change",
                "<body><div id=box class=red></div></body>",
                "html,body{margin:0;background:transparent}#box{position:absolute;left:0;top:0;width:50%;height:100%}.red{background:#ff0000}.blue{background:#0000ff}");
            for (int i = 0; i < SettleFrames; i++) yield return null;
            Capture();
            AssertColour(Band(20, 140), 1f, 0f, 0f, "red at first");
            doc.Query("#box").SetAttribute("class", "blue");
            for (int i = 0; i < SettleFrames; i++) yield return null;
            Capture();
            AssertColour(Band(20, 140), 0f, 0f, 1f, "an attribute change repaints on the next frames");
            Object.Destroy(doc.gameObject);
            yield return null;
        }

        // backdrop-filter through the pass: the copy of the camera target must
        // be sampled the right way up, or a top-half element filters the bottom
        // half. Red over blue with the top half inverted must yield a cyan band
        // and a blue band; a flipped copy would yield yellow (inverted blue)
        // over the top and leave the red beneath untouched. Which band is which
        // in the capture is orientation and not asserted.
        [UnityTest]
        public IEnumerator Pass_AppliesABackdropFilter_ToTheRightPixels()
        {
            var doc = NewDocument("doc-backdrop",
                "<body><div id=top></div><div id=bottom></div><div id=glass></div></body>",
                "html,body{margin:0;background:transparent}#top,#bottom,#glass{position:absolute;left:0;width:100%;height:50%}" +
                "#top{top:0;background:#ff0000}#bottom{top:50%;background:#0000ff}#glass{top:0;backdrop-filter:invert(1)}");
            for (int i = 0; i < SettleFrames; i++) yield return null;
            Capture();
            // The copy is a sample of the target, and the back buffer cannot
            // be sampled: with a backdrop draw due, the feature must have put
            // the frame through URP's intermediate texture.
            Assert.That(UIRenderGraphPass.LastRecordedFrame, Is.EqualTo(Time.frameCount), "the pass recorded this frame");
            Assert.That(UIRenderGraphPass.LastTargetWasBackBuffer, Is.False, "a backdrop-filter frame draws into the intermediate texture, not the back buffer");
            Color upper = Rows(Height * 6 / 10, Height), lower = Rows(0, Height * 4 / 10);
            bool upperCyan = IsColour(upper, 0, 1, 1), lowerCyan = IsColour(lower, 0, 1, 1);
            bool upperBlue = IsColour(upper, 0, 0, 1), lowerBlue = IsColour(lower, 0, 0, 1);
            Assert.That((upperCyan && lowerBlue) || (lowerCyan && upperBlue),
                "one half is the inverted red (cyan) and the other the untouched blue; got " + upper + " / " + lower);
            Object.Destroy(doc.gameObject);
            yield return null;
        }

        // URP draws into a target of renderScale times the camera's pixels.
        [UnityTest]
        public IEnumerator Pass_IsolatesOpacityGroups_AndTheirBackdropRoots([Values(1f, 0.5f, 1.5f)] float renderScale)
        {
            Assume.That(UrpFeatureStatus.UrpActive, "the project renders with URP");
            UniversalRenderPipeline.asset.renderScale = renderScale;
            var doc = NewDocument("doc-opacity-group",
                "<body><div id=group><div id=a></div><div id=b></div><div id=glass></div></div></body>",
                "html,body{margin:0;background:red}#group{position:absolute;inset:0;opacity:.5}" +
                "#a,#b{position:absolute;left:0;top:0;width:50%;height:100%;background:black}" +
                "#glass{position:absolute;left:50%;top:0;width:50%;height:100%;backdrop-filter:brightness(0)}");
            for (int i = 0; i < SettleFrames; i++) yield return null;
            Capture();
            Assert.That(UIRenderGraphPass.LastTargetWasBackBuffer, Is.False, "groups request an intermediate target");
            // URP blends in linear space; readback is sRGB encoded.
            float half = Mathf.LinearToGammaSpace(.5f);
            AssertColour(Band(20,140), half,0,0, "overlap gets group opacity once");
            AssertColour(Band(180,300), 1,0,0, "empty local backdrop stays transparent");
            doc.Query("#group").SetAttribute("style", "opacity:1");
            for (int i = 0; i < SettleFrames; i++) yield return null;
            Capture();
            AssertColour(Band(20,140), 0,0,0, "retained group removal draws opaque children");
            AssertColour(Band(180,300), 0,0,0, "removed backdrop root exposes page background");
            Object.Destroy(doc.gameObject);
            yield return null;
        }

        [UnityTest]
        public IEnumerator Pass_BlursTheBackdrop_AcrossAnEdge()
        {
            var doc = NewDocument("doc-blur",
                "<body><div id=left></div><div id=right></div><div id=glass></div></body>",
                "html,body{margin:0;background:transparent}#left,#right,#glass{position:absolute;top:0;height:100%}" +
                "#left{left:0;width:50%;background:#ff0000}#right{left:50%;width:50%;background:#0000ff}#glass{left:0;width:100%;backdrop-filter:blur(10px)}");
            for (int i = 0; i < SettleFrames; i++) yield return null;
            Capture();
            Color nearLeft = tex.GetPixel(Width / 2 - 4, Height / 2), nearRight = tex.GetPixel(Width / 2 + 4, Height / 2);
            Assert.That(nearLeft.b, Is.GreaterThan(0.1f), "blue bled into the red side of the edge: " + nearLeft);
            Assert.That(nearRight.r, Is.GreaterThan(0.1f), "red bled into the blue side: " + nearRight);
            AssertColour(Band(5, 60), 1f, 0f, 0f, "far from the edge the red is untouched");
            Object.Destroy(doc.gameObject);
            yield return null;
        }

        Color Rows(int y0, int y1) {
            float r = 0, g = 0, b = 0;
            int n = 0;
            for (int y = y0; y < y1; y++) {
                for (int x = 0; x < Width; x++) {
                    Color c = tex.GetPixel(x, y);
                    r += c.r; g += c.g; b += c.b; n++;
                }
            }
            return new Color(r / n, g / n, b / n);
        }

        static bool IsColour(Color got, float r, float g, float b) =>
            Mathf.Abs(got.r - r) < 0.12f && Mathf.Abs(got.g - g) < 0.12f && Mathf.Abs(got.b - b) < 0.12f;

        [UnityTest]
        public IEnumerator Pass_LoadsPackagedImageAndFonts_AndUpdatesBindings() {
            // Resources returns bytes from the player data, never a checkout path.
            var asset = Resources.Load<TextAsset>("WevaTests/player-image");
            Assert.That(asset, Is.Not.Null, "the image fixture is included in the player");
            Assert.That(Resources.Load<Font>("Fonts/Weva-Default"), Is.Not.Null, "the default font is packaged");
            var go = new GameObject("doc-packaged");
            go.SetActive(false);
            try {
                var doc = go.AddComponent<WevaDocument>();
                doc.AutoInput = false;
                doc.TargetCamera = cam;
                doc.SystemFontFallback = false;
                doc.AssetReader = path => path.EndsWith("player-image.png", System.StringComparison.Ordinal) ? asset.bytes : null;
                doc.InlineHtml = "<body><img src='player-image.png'><p id=label>{{ Name }}</p><button id=go on-click=Go>Go</button></body>";
                doc.InlineCss = "html,body{margin:0;background:transparent}img{position:absolute;left:0;top:0;width:150px;height:200px}p{position:absolute;left:170px;top:0;margin:0;color:white;font-size:32px}button{position:absolute;left:170px;top:100px;background:transparent;border:0;color:black}";
                go.SetActive(true);
                Assert.That(doc.Document, Is.Not.Null, doc.LastError);
                var controller = new PlayerController();
                var data = new Dictionary<string, object> { ["Name"] = "Camp" };
                doc.Bind(data, controller);
                doc.PrepareForRenderViewport(Width, Height);
                for (int i = 0; i < SettleFrames; i++) yield return null;
                Capture();
                AssertColour(Band(20, 140), 0f, 1f, 0f, "packaged PNG is decoded and drawn");
                Assert.That(Band(170, 300).r, Is.GreaterThan(0.01f), "packaged font draws text without system fallback");
                Assert.That(doc.Query("#label").Text, Is.EqualTo("Camp"));
                Assert.That(doc.Query("#go").Focus(), Is.True);
                doc.Document.Key(Weva.Native.weva_key.WEVA_KEY_ENTER, true);
                doc.Document.Key(Weva.Native.weva_key.WEVA_KEY_ENTER, false);
                doc.PumpEvents();
                Assert.That(controller.Clicks, Is.EqualTo(1), "player dispatches the controller handler");
                data["Name"] = "Trail";
                doc.RequestRefresh();
                for (int i = 0; i < SettleFrames; i++) yield return null;
                Assert.That(doc.Query("#label").Text, Is.EqualTo("Trail"));
            } finally {
                Object.Destroy(go);
                Resources.UnloadAsset(asset);
            }
            yield return null;
        }

        [UnityEngine.Scripting.Preserve]
        public sealed class PlayerController {
            public int Clicks;
            [UnityEngine.Scripting.Preserve]
            public void Go() { Clicks++; }
        }

        [UnityTest]
        public IEnumerator Pass_DrawsText() {
            // White text on the left, nothing on the right: glyph coverage makes
            // the left band brighter than black, the right band stays black.
            // Alternate real faces and kerned pairs to exercise cached tables
            // together with the glyph atlas and render pass.
            var doc = NewDocument("doc-text",
                "<body><p>L-AV To<br><span style='font-weight:400'>L-AV To</span><br>L-AV To<br><span style='font-weight:400'>L-AV To</span></p></body>",
                "html,body{margin:0;background:transparent}p{margin:0;width:50%;color:#fff;font-size:40px;line-height:1;font-weight:700;overflow:hidden;white-space:nowrap}");
            for (int i = 0; i < SettleFrames; i++) yield return null;
            Capture();
            Color left = Band(0, 150), right = Band(180, 300);
            Assert.That(left.r + left.g + left.b, Is.GreaterThan(0.15f), "glyphs were drawn on the left (" + left + ")");
            AssertColour(right, 0f, 0f, 0f, "nothing on the right");
            Object.Destroy(doc.gameObject);
            yield return null;
        }
    }
}
#endif
