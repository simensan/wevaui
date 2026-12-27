using NUnit.Framework;

namespace Weva.Tests.EditorTests {
    // The editor assembly's entry points exist and are the types the docs
    // name: the WevaDocument inspector, the Elements window, the setup.
    public class EditorSmokeTests {
        [Test]
        public void Editor_types_are_present() {
            Assert.That(typeof(Weva.EditorTools.WevaDocumentEditor), Is.Not.Null);
            Assert.That(typeof(Weva.EditorTools.DevTools.NativeElementsWindow), Is.Not.Null);
            Assert.That(typeof(Weva.EditorTools.Setup.UrpFeatureSetup), Is.Not.Null);
            Assert.That(typeof(Weva.EditorTools.Documents.UIDocumentAssetWatcher), Is.Not.Null);
            Assert.That(typeof(Weva.EditorTools.Documents.WevaDocumentLinkBaker), Is.Not.Null);
        }

        // Loading the editor must not edit the project's settings: builds have
        // the shaders from Resources, with no entry in the settings.
        [Test]
        public void The_shader_setup_runs_only_when_asked() {
            foreach (var method in UnityEditor.TypeCache.GetMethodsWithAttribute<UnityEditor.InitializeOnLoadMethodAttribute>())
                Assert.That(method.DeclaringType, Is.Not.EqualTo(typeof(Weva.EditorTools.Setup.ShaderIncludeSetup)));
            Assert.That(UnityEngine.Resources.Load<UnityEngine.Shader>("Weva-NativeMesh"), Is.Not.Null);
            Assert.That(UnityEngine.Resources.Load<UnityEngine.Shader>("Weva-NativeBackdrop"), Is.Not.Null);
        }
    }
}
