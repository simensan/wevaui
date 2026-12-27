using System.Collections.Generic;
using UnityEditor;
using UnityEditor.Build;
using UnityEditor.Build.Reporting;
using UnityEngine;
using UnityEngine.SceneManagement;
using Weva.Native;

namespace Weva.EditorTools.Documents {
    // Linked stylesheets and imports are baked before a build: scene-placed
    // documents as each scene is processed (and on entering play mode,
    // harmlessly: the editor path prefers the live file), documents on
    // prefab assets once at the start of the build, so one instantiated at
    // runtime carries its sheets too. The editor prefers live files under
    // BasePath (the document asset's folder by default).
    public sealed class WevaDocumentLinkBaker : IProcessSceneWithReport, IPreprocessBuildWithReport {
        public int callbackOrder => 0;

        public void OnProcessScene(Scene scene, BuildReport report) {
            foreach (GameObject root in scene.GetRootGameObjects()) {
                foreach (WevaDocument doc in root.GetComponentsInChildren<WevaDocument>(true)) {
                    Bake(doc);
                }
            }
        }

        public void OnPreprocessBuild(BuildReport report) {
            int baked = BakePrefabs();
            if (baked > 0) Debug.Log("Weva: baked linked stylesheets into " + baked + " prefab document(s) for the build.");
        }

        [MenuItem("Window/Weva/Setup/Bake Linked Stylesheets in Prefabs", priority = 40)]
        public static void BakePrefabsFromMenu() {
            int baked = BakePrefabs();
            EditorUtility.DisplayDialog("Weva", baked > 0
                ? "Baked linked stylesheets into " + baked + " prefab document(s)."
                : "No prefab document needed baking.", "OK");
        }

        /// <summary>
        /// Bakes every WevaDocument on every prefab asset in the project whose
        /// baked sheets are out of date. Returns how many documents changed.
        /// Prefabs whose bake is already current are not touched, so a build
        /// does not dirty the project.
        /// </summary>
        public static int BakePrefabs() => BakePrefabs(DocumentPrefabs());

        /// <summary>
        /// The prefabs that hold a WevaDocument, nested ones too. Asks the
        /// asset database what each depends on, because loading every prefab
        /// of a large project for this makes each build slow.
        /// </summary>
        public static List<string> DocumentPrefabs() {
            string script = DocumentScriptPath();
            var paths = new List<string>();
            foreach (string guid in AssetDatabase.FindAssets("t:Prefab")) {
                string path = AssetDatabase.GUIDToAssetPath(guid);
                if (script == null || System.Array.IndexOf(AssetDatabase.GetDependencies(path, true), script) >= 0) paths.Add(path);
            }
            return paths;
        }

        static string DocumentScriptPath() {
            foreach (string guid in AssetDatabase.FindAssets(nameof(WevaDocument) + " t:MonoScript")) {
                string path = AssetDatabase.GUIDToAssetPath(guid);
                var script = AssetDatabase.LoadAssetAtPath<MonoScript>(path);
                if (script != null && script.GetClass() == typeof(WevaDocument)) return path;
            }
            return null;
        }

        /// <summary>Bakes only the supplied prefab paths, for targeted tooling and isolated tests.</summary>
        public static int BakePrefabs(IEnumerable<string> paths) {
            if (paths == null) throw new System.ArgumentNullException(nameof(paths));
            int changed = 0;
            foreach (string path in paths) {
                if (string.IsNullOrEmpty(path) || !path.EndsWith(".prefab")) continue;
                var prefab = AssetDatabase.LoadAssetAtPath<GameObject>(path);
                if (prefab == null || prefab.GetComponentInChildren<WevaDocument>(true) == null) continue;
                GameObject contents = PrefabUtility.LoadPrefabContents(path);
                try {
                    bool dirty = false;
                    foreach (WevaDocument doc in contents.GetComponentsInChildren<WevaDocument>(true)) {
                        var before = doc.BakedLinkedStylesheets;
                        var beforeImports = doc.BakedStylesheetImports;
                        Bake(doc);
                        var after = doc.BakedLinkedStylesheets;
                        var afterImports = doc.BakedStylesheetImports;
                        if (!Same(before.Hrefs, after.Hrefs) || !Same(before.Css, after.Css) ||
                            !Same(beforeImports.Urls, afterImports.Urls) || !Same(beforeImports.Css, afterImports.Css)) {
                            dirty = true;
                            changed++;
                        }
                    }
                    if (dirty) PrefabUtility.SaveAsPrefabAsset(contents, path);
                } finally {
                    PrefabUtility.UnloadPrefabContents(contents);
                }
            }
            return changed;
        }

        static bool Same(string[] a, string[] b) {
            if (a == null || b == null) return (a == null || a.Length == 0) && (b == null || b.Length == 0);
            if (a.Length != b.Length) return false;
            for (int i = 0; i < a.Length; i++) if (a[i] != b[i]) return false;
            return true;
        }

        /// <summary>Bakes one document's linked sheets and imports under its asset base. Returns the direct link count.</summary>
        public static int Bake(WevaDocument doc) {
            if (doc == null) return 0;
            string dir = string.IsNullOrEmpty(doc.BasePath) ? doc.DocumentAssetDirectory() : doc.BasePath;
            using (var resolver = new NativeDocument(1, 1, useUserAgentStylesheet: false)) {
                resolver.SetBasePath(dir);
                return doc.BakeLinkedStylesheets(href => WevaDocument.ReadEditorStylesheet(resolver.ResolveAssetPath(href)));
            }
        }
    }
}
