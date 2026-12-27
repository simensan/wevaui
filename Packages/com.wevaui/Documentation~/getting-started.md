# Getting Started

[← Back to index](index.md)

This page takes you from an empty Unity project to a rendered HTML/CSS
document on screen.

## Requirements

- Unity **6000.3** or newer (the package manifest pins `unity: "6000.3"`).
- **URP** — the package's render pass is a URP `ScriptableRendererFeature`.
- **Input System** — the document reads the mouse, keyboard, touch, gamepad
  and IME through it (pulled in as a package dependency).
- The native plugin runs on **Windows x64**; other platforms are unverified. It
  is not in the Git repository: build it once, as below.
- Scripting backend: IL2CPP-compatible. Binding is reflection over public
  members (no `Reflection.Emit`); keep `[UIBind]` members and handler methods
  out of managed code stripping (they are looked up by name).

## Install

A checkout holds the plugin's sources, not its binary. Build it first, with
CMake, Ninja and Visual Studio's C++ tools, from the root of the checkout:

```
cmake -S hosts/unity -B build-unity -G Ninja -DCMAKE_BUILD_TYPE=Release -DWEVA_UNITY_BIN=x86_64
cmake --build build-unity
```

`hosts/unity/README.md` says where the result goes and how to test it. Without
it the inspector reports that the native plugin is not in the package.

For this checkout, use Package Manager → **Add package from disk** → select
`Packages/com.wevaui/package.json`.

To install a remote revision instead, add the package to `Packages/manifest.json`:

```json
"com.wevaui": "https://github.com/simensan/wevaui.git?path=Packages/com.wevaui"
```

Unity keeps such a package read-only, so the plugin has to come from elsewhere:
put a `weva_core.dll` built from the same revision under your project's
`Assets/Plugins/x86_64`.

This follows the remote default branch, which may differ from your local
checkout. Use an existing tag or commit suffix to pin a revision; the package's
version number alone does not establish that a matching release tag exists.

The **Phase One Demo** sample (Package Manager → Weva → Samples) is a complete
scene that exercises the whole pipeline end-to-end; import it to confirm the
package works before authoring your own UI.

## Author with AI

Weva's whole premise is that AI models already know web HTML/CSS — there is no
Unity dialect to teach them. So the fastest way to a first screen is to tell
your AI model of choice:

> **"Create a main menu UI using Weva — standard HTML and CSS, no framework,
> one `.html` and one `.css` file."**

Drop whatever it produces into `Assets/UI/` and mount it (next two sections).
Check generated markup against the [HTML](supported-html.md) and
[CSS](supported-css.md) references; unsupported features are not all diagnosed.
For an AI coding agent working inside your project
(Claude Code, Cursor, Copilot), point it at the repo's
[`AI_REFERENCE.md`](https://github.com/simensan/wevaui/blob/main/AI_REFERENCE.md)
so it knows the exact capability envelope and integration API.

## Author the HTML/CSS

Drop `.html` and `.css` files into `Assets/UI/` — Unity imports them as
`TextAsset`s. A document references its stylesheet with a `<link>`:

```html
<!-- Assets/UI/menu.html -->
<link rel="stylesheet" href="menu.css" />
<main class="menu">
  <h1>My Game</h1>
  <button id="start" on-click="OnStart">Start</button>
</main>
```

```css
/* Assets/UI/menu.css */
.menu { display: flex; flex-direction: column; gap: 16px; padding: 24px; }
button { padding: 8px 16px; border-radius: 8px; background: #4f46e5; color: white; }
button:hover { background: #6366f1; }
```

A `<link href>` resolves **next to the document asset** (the same folder);
`<style>` elements and `@import` inside a sheet work too. You can also assign
stylesheets directly in the inspector instead of, or in addition to, `<link>`
— the page's own sheets apply first, the inspector's after, so a later
declaration wins as in a browser.

## Mount the document

`WevaDocument` (component menu **Weva → UI Document**, or **GameObject →
Weva → New WevaDocument**) is the author-facing MonoBehaviour. It holds your
HTML + stylesheet `TextAsset`s and hosts the engine — the shared C++ core that
parses, cascades, lays out and paints the page.

Inspector fields map to these properties:

| Property | Meaning |
|---|---|
| `DocumentAsset` | The `.html` `TextAsset`. `InlineHtml` is used when none is set. |
| `StylesheetAssets` | Zero or more `.css` `TextAsset`s, applied in order after the page's `<link>`s. |
| `SortingOrder` | Paint order across multiple documents. |
| `TargetCamera` | The only camera that draws the document, also into its render texture; of a camera stack, the base camera. Empty: every game camera that renders to the screen. |
| `PrefersDarkColorScheme` | Answers `@media (prefers-color-scheme: dark)` / `light-dark()`. |
| `Font` / `Bold` / `Italic` / `Fallbacks` | The UI face and its real bold/italic files; faces tried for code points it lacks. The package's Inter and symbol face when empty. |
| `SystemFontFallback` | The machine's fonts: a family the page names in `font-family` resolves to the installed font of that name, and after the fallbacks the platform's UI and symbol fonts serve a script or glyph none of the faces carry (on by default; off for machine-independent output). |
| `BasePath` | Directory that `url()`, `@import` and `@font-face` sources resolve against. Defaults to the document asset's folder in the editor. |
| `UseUserAgentStylesheet` | The browser defaults (`<h1>` size, `<button>` look, …). On. |
| `AutoInput` | Read the Input System every frame and feed the document. On. |
| `FollowScreenSafeArea` | Feed `Screen.safeArea` to `env(safe-area-inset-*)`. Off (a desktop has no insets). |

The inspector also shows the URP renderer-feature check with a one-click fix,
the core's HTML diagnostics (what it recovered from) and its last error, and a
**Reload** button — the document is alive in edit mode too (`[ExecuteAlways]`),
so the Game view shows the page without entering play.

## Wire a controller

Attach a controller script next to the `WevaDocument` and register it:

```csharp
using UnityEngine;
using UnityEngine.SceneManagement;
using Weva;
using Weva.Binding;

public sealed class MainMenu : MonoBehaviour {
    [UIBind] public int CoinCount;

    void Awake() => GetComponent<WevaDocument>().SetController(this);

    public void OnStart() => SceneManager.LoadScene("Game");
}
```

- `[UIBind]` fields/properties are reachable from `{{ CoinCount }}` placeholders
  in HTML text and attribute values; a plain controller is read once per
  frame, so mutating the field is enough.
- `on-click="OnStart"` calls the controller's public `OnStart()` — or
  `OnStart(string id)` to receive the element's `id`.
- `SetController(...)` binds without reparsing; `GetController<T>()` reads it
  back.

See [`AuthoringGuide.md`](AuthoringGuide.md) for the full binding, event, and
form story.

## URP render setup

The renderer is a `ScriptableRendererFeature`. Add `UIBatchedRendererFeature`
to your URP Renderer asset's **Renderer Features** list. It injects a render
pass at `AfterRendering` for ordinary documents. Documents using backdrop
effects run at `AfterRenderingPostProcessing` with an intermediate color target
so the pass can sample the background.

Three equivalent ways to set it up — all idempotent, and all also add the
Weva shaders to **Always Included Shaders** (a player build has them anyway,
from the package's `Resources` folder; loading the editor changes no setting):

- **Menu:** `Window > Weva > Setup > Add URP Renderer Feature`.
- **Inspector:** if the feature is missing, the `WevaDocument` inspector shows
  a warning with an **Add URP Renderer Feature + shader includes** button.
- **Script / AI agents / CI:** call
  `Weva.EditorTools.Setup.UrpFeatureSetup.ApplyNonInteractive()` from editor
  code, or headless:

  ```
  Unity -batchmode -quit -projectPath <project> -executeMethod Weva.EditorTools.Setup.UrpFeatureSetup.ApplyNonInteractive
  ```

Without the feature nothing draws: the core's draw list has no pass to land
in.

> **Screen-space only.** A `WevaDocument` draws as a screen-space overlay into
> the camera colour target; layering across documents is `SortingOrder`. A
> camera that renders to a texture (a minimap, a portrait) draws no document
> unless it is the document's `TargetCamera`, and with several cameras on the
> screen (split screen, a second display) each document wants a `TargetCamera`
> too: a page has one size. There is no built-in **world-space** mode — for UI
> on a 3D surface, give the document a `TargetCamera` with a `RenderTexture`
> and sample that on a material yourself. `AutoInput` reads the screen's
> pointer, so turn it off for such a page.

## Viewport sizing

Weva uses a **logical pixel** model: `1px` = 1 logical pixel. `em` follows the
element's font size and `rem` the root's; the default root size is 16px.
The layout viewport — what `vw`/`vh`
and `@media (width)` resolve against — is what its camera covers, in pixels:
the document starts at `Screen.width × Screen.height` and follows
the pass's target size (`PrepareForRenderViewport`) when the Game view resizes.
`FollowScreenSafeArea` pipes `Screen.safeArea` into `env(safe-area-inset-*)`,
scaled to the document's viewport.

## Hot reload

Changes to referenced HTML, assigned or linked CSS, imported sheets, and
requested image/font URLs reload the document after asset import completes,
in play mode and edit mode. Deletions, moves, and creating a previously missing
dependency count too. The controller stays attached and its `[UIBind]` values
survive. From code, `doc.Reload()` also refreshes images and `@font-face` URL data.

## Player builds

A Windows x64 Mono development player has passed the six automated UI render
checks, including packaged PNG bytes supplied through `AssetReader`, the default
font with system fallback disabled, controller actions and binding updates.
IL2CPP and release stripping still need verification in your exported game.

From the repository, repeat the player smoke run with a licensed Unity editor
and Windows build support (a graphics device is required):

```powershell
python Tools/run_unity_player_tests.py --unity "C:/Program Files/Unity/Hub/Editor/6000.4.1f1/Editor/Unity.exe" --out .utmp/player-smoke-new
```

Use a new output directory for each run. It contains the executable, XML results,
screenshots, build log and pass/fail receipt. The runner builds only Unity's
generated test scene and uses the project's configured scripting backend.
For projects migrated from 0.1, remove missing legacy `UIRendererFeature`
entries from URP renderer assets; retain `UIBatchedRendererFeature`. A missing
feature can crash Unity's player shader build even when editor rendering works.

Linked stylesheets and their nested imports are baked into scene documents
and prefab assets automatically before a build. Imports from `<style>`,
inspector sheets and `InlineCss` are included too. The core parser discovers
them, preserving source paths, conditions and cycle handling. The editor
prefers live files under `BasePath` (the document asset's folder by default).

Custom build steps can call `doc.BakeLinkedStylesheets(read)`, where `read`
serves document-relative CSS URLs; its return value counts direct links.
Editor tooling can use `WevaDocumentLinkBaker.BakePrefabs(paths)` to bake
selected prefab assets. An edit to an imported sheet updates the bake even
when the linked root has not changed.

`url()` images and `@font-face` files resolve through the core's asset
reader, which reads files relative to `BasePath`. A player that does not ship
its UI as files supplies its own reader
(`doc.AssetReader = path => bytes`) to serve Addressables or bundles.

---

Next: [Supported HTML](supported-html.md) · [Supported CSS](supported-css.md)
