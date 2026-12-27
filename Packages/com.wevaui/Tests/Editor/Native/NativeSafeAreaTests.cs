// ABI minor 36: the host's safe-area insets reach env(safe-area-inset-*)
// through the C# wrapper, and a change restyles a live document.
using NUnit.Framework;
using UnityEngine;
using Weva.Native;

namespace Weva.Tests.EditorTests.Native
{
    public class NativeSafeAreaTests
    {
        private NativeDocument _doc;

        [SetUp]
        public void Open()
        {
            _doc = new NativeDocument(400, 300);
            _doc.LoadHtml("<div id=\"p\"></div><div id=\"q\"></div>");
            _doc.SetCss("body{margin:0}"
                + "#p{padding-top:env(safe-area-inset-top);padding-left:env(safe-area-inset-left, 3px);height:10px}"
                + "#q{margin-top:calc(env(safe-area-inset-bottom) + 2px);height:10px}");
            _doc.Update(0);
        }

        [TearDown]
        public void Close()
        {
            _doc.Dispose();
        }

        private NativeBounds Bounds(string selector)
        {
            _doc.Update(0);
            Assert.That(_doc.TryGetBounds(_doc.Query(selector), out NativeBounds b), selector + " exists");
            return b;
        }

        [Test]
        public void Default_IsZeroNotTheFallback()
        {
            Assert.That(Bounds("#p").Height, Is.EqualTo(10));
            Assert.That(Bounds("#p").X, Is.EqualTo(0));
            Assert.That(Bounds("#q").Y, Is.EqualTo(12));
        }

        [Test]
        public void InsetsSurviveDisableAndEnable()
        {
            using var host = new Host();
            host.Ui.SetSafeAreaInsets(44, 0, 20, 8);
            Assert.That(host.PaddingTop(), Is.EqualTo(44));
            host.Ui.enabled = false;
            host.Ui.enabled = true;
            Assert.That(host.PaddingTop(), Is.EqualTo(44));
        }

        [Test]
        public void ScreenInsetsSurviveDisableAndFollowARotation()
        {
            using var host = new Host();
            // A notch over the top tenth of the screen, whatever its size here.
            WevaDocument.ScreenSafeArea = () => new Rect(0, 0, Screen.width, Screen.height * 0.9f);
            host.Ui.FollowScreenSafeArea = true;
            host.Ui.PrepareForRenderViewport(300, 1000);
            host.Ui.Prepare();
            Assert.That(host.PaddingTop(), Is.EqualTo(100).Within(0.1));
            // The render pass learns the new size, after this frame's Update.
            host.Ui.PrepareForRenderViewport(1000, 300);
            Assert.That(host.PaddingTop(), Is.EqualTo(30).Within(0.1), "resized with the viewport");
            host.Ui.Prepare();
            Assert.That(host.PaddingTop(), Is.EqualTo(30).Within(0.1));

            host.Ui.enabled = false;
            host.Ui.enabled = true;
            host.Ui.PrepareForRenderViewport(300, 500);
            Assert.That(host.PaddingTop(), Is.EqualTo(50).Within(0.1), "a new document has the insets too");
        }

        private sealed class Host : System.IDisposable
        {
            private readonly GameObject _go = new GameObject("safe-area-host");
            private readonly System.Func<Rect> _screen = WevaDocument.ScreenSafeArea;
            public readonly WevaDocument Ui;

            public Host()
            {
                Ui = _go.AddComponent<WevaDocument>();
                Ui.AutoInput = false;
                Ui.InlineHtml = "<div id=p></div>";
                Ui.InlineCss = "body{margin:0}#p{padding-top:env(safe-area-inset-top)}";
                Ui.Reload();
                Assert.That(Ui.Document, Is.Not.Null, Ui.LastError);
            }

            public double PaddingTop()
            {
                NativeDocument document = Ui.Document;
                document.Update(0);
                Assert.That(document.TryGetBounds(document.Query("#p"), out NativeBounds b), Is.True);
                return b.Height;
            }

            public void Dispose()
            {
                WevaDocument.ScreenSafeArea = _screen;
                Object.DestroyImmediate(_go);
            }
        }

        [Test]
        public void Insets_PadAndRestyle()
        {
            _doc.SetSafeAreaInsets(44, 0, 20, 8);
            Assert.That(Bounds("#p").Height, Is.EqualTo(54));
            Assert.That(Bounds("#q").Y, Is.EqualTo(54 + 22));
            _doc.SetSafeAreaInsets(0, 0, 0, 0);
            Assert.That(Bounds("#p").Height, Is.EqualTo(10));
        }
    }
}
