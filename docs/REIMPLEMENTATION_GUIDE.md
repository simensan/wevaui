# Weva architecture and C++ reimplementation guide

This guide explains the engine that exists in this repository: its boundaries,
data structures, algorithms, host requirements and verification strategy. It is
intended for someone implementing a similar engine in another C++ codebase.
It also explains the smaller task of embedding the existing core in a new host.

The source is authoritative. Some older comments describe the former C# engine
or phases of the original port; they are historical context, not a second live
implementation. Current support and limits are in
[product readiness](PRODUCT_READINESS.md),
[HTML support](../Packages/com.wevaui/Documentation~/supported-html.md) and
[CSS support](../Packages/com.wevaui/Documentation~/supported-css.md).

## 1. What the system is

Weva is a retained HTML/CSS game UI engine. It consumes markup, stylesheets,
host data and input, maintains document and interaction state, computes layout,
and publishes textured triangle commands. The game host supplies actual fonts,
input devices, assets and graphics submission.

The portable engine is already C++: `libweva`. Unity and Godot do not each have
an independent layout engine. They call the same core through `weva_c.h`.
There is no JavaScript runtime, browser process, networking stack or embedded
Chromium renderer. Chrome is a verification reference, not a runtime dependency.

```mermaid
flowchart TD
  H[HTML / CSS / templates] --> P[Parsing and component expansion]
  D[Host data] --> B[Binding refresh and keyed rows]
  P --> DOM[Retained DOM]
  B --> DOM
  I[Host input] --> S[Interaction and form state]
  DOM --> C[Cascade and computed styles]
  S --> C
  C --> X[Box construction]
  X --> L[Layout / positioning / overflow]
  F[Host font metrics and shaping] --> L
  L --> R[Paint / raster caches / glyph atlas]
  F --> R
  A[Host asset reader] --> R
  R --> O[Published draws / texture views / versions]
  O --> G[Host graphics API]
  S --> E[Queued events]
  E --> K[Game controller]
  K --> D
```

A useful separation when rebuilding it is:

1. **Document model:** markup, attributes, live control values and identities.
2. **Style model:** selector matching, cascade and dependencies.
3. **Layout model:** generated boxes and their used geometry.
4. **Paint model:** ordered commands, raster assets and clips.
5. **Interaction model:** focus, gestures, editing, controls and event queues.
6. **Host adapter:** operating system and game-engine services.

These models are connected but have different lifetimes. Combining them into
one mutable tree makes incremental updates and resource ownership much harder.

## 2. Technology stack and dependencies

| Layer | Actual implementation | Why it exists |
|---|---|---|
| Core | C++17, static `weva` library, C ABI | Portable parsing, style, layout, paint and interaction |
| Build | CMake 3.20+, Ninja/MSBuild; GCC, Clang and MSVC | Core, tools, native host libraries and diagnostics |
| Error policy | Status codes; no core exception unwinding; no RTTI dependence | Predictable native boundaries |
| Numeric policy | Double-precision layout; no fast-math | Stable CSS geometry and browser comparisons |
| Unicode | Generated Unicode 17 tables and pinned ICU4C 78.3 | Graphemes, text properties, bidi and collation search |
| URL validation | Ada 4.0, isolated private C++20 object target | Browser-like URL validation; not a network client |
| Numeric forms | Vendored Blink WTF Decimal | Browser-like decimal range/step behavior |
| Images | Core PNG decoder; stb_image configured for JPEG | PNG/JPEG pixels independent of either host |
| Godot | GDExtension, godot-cpp, `WevaDocument` Control, TextServer | Engine integration, real shaping and rendering |
| Unity | C# package, native plugin/PInvoke, FontEngine, Input System, URP RenderGraph | Component API, fonts, input and rendering |
| Tooling | Python, Node.js/Puppeteer, pinned Chrome | Packaging, benchmarks, layout and behavior oracles |

The Unity package declares Unity 6000.3+, URP 17 and Input System 1.7. Those
are package requirements, not proof of every platform. The Godot addon targets
the 4.7 API; qualified editor/template builds matter for text correctness.
See [the root build](../CMakeLists.txt),
[the core build](../libweva/CMakeLists.txt),
[Unity package metadata](../Packages/com.wevaui/package.json) and
[the dependency inventory](../third_party/notices.json).

The core's ICU build is deliberately configured: statically linked, symbol
suffixed, with filtered embedded data. It disables substantial unused features,
including regular expressions, formatting, file IO and dynamic loading.
It does not depend on whatever ICU happens to be installed on a user's machine.

The repository is MIT-licensed. The dependency inventory and individual notices
must be considered separately when moving source; copying the root license alone
does not carry every dependency's notice. See [LICENSE.md](../LICENSE.md).

## 3. Source map

| Responsibility | Main source locations |
|---|---|
| Public native contract | `libweva/include/weva_c.h` |
| Document orchestration, handles, host callbacks and interaction | `libweva/src/weva_c.cpp` |
| Published draw list and its reuse; host callback adapters | `libweva/src/collecting_backend.h`, `libweva/src/host_backends.h` |
| DOM, mutation notifications, form state | `dom.cpp`, `form_state.cpp`, `temporal_value.cpp` |
| HTML tokens, normalization and tree construction | `html_tokenizer.cpp`, `html_parser.cpp`, `html_tables.cpp` |
| CSS syntax and property registration | `css_tokenizer.cpp`, `css_parser.cpp`, `css_properties.cpp`, `generated/css_properties.inc` |
| Selectors and cascade | `selector_parser.cpp`, `selector_matcher.cpp`, `cascade.cpp`, `computed_style.cpp` |
| CSS values and resolution | `css_value.cpp`, `css_calc.cpp`, `style_resolver.cpp`, `shorthand.cpp`, `variable_resolver.cpp`, `keyword_resolver.cpp` |
| Conditional/scoped CSS | `media.cpp`, `container_query*.cpp`, `at_property.cpp`, `component_scoping.cpp` |
| Components and binding | `components.cpp`, `binding.cpp` |
| Layout tree | `box.cpp`, `box_builder.cpp` |
| Formatting contexts | `block_layout.cpp`, `inline_layout.cpp`, `flex.cpp`, `grid.cpp`, `table_layout.cpp`, `multicol.cpp`, `writing_mode.cpp` |
| Positioning and scrolling | `positioning.cpp`, `anchor.cpp`, `sticky.cpp`, `scroll_snap.cpp`, `scrollbar.cpp` |
| Incremental work | `invalidation.cpp`, `incremental_layout.cpp`, retained style/paint machinery in `weva_c.cpp` |
| Painting and geometry | `paint.cpp`, `tessellate.cpp`, `geometry.cpp`, `background.cpp`, `border_image.cpp` |
| Fonts and text | `font_interface.cpp`, `font_metrics.cpp`, `glyph_atlas.cpp`, `bidi.cpp`, `grapheme.cpp`, `text_classes.cpp` |
| Images and workers | `image_decode.cpp`, `image_decode_jpeg.cpp`, `image_store.cpp`, private image scheduler |
| Motion | `animation.cpp`, `keyframes.cpp` |
| Independent raster backend | `software_renderer.cpp` |

The paths in this table are under `libweva/src` unless stated otherwise.
The [public C++ headers](../libweva/include/weva) describe subsystem interfaces.
`weva_c.cpp` is an important ownership/orchestration module, not merely a list
of trivial FFI wrappers. A fresh implementation can retain the same seams while
organizing that orchestration into smaller cohesive owners.

## 4. Document lifecycle and frame processing

### Creation and loading

Creation establishes viewport, root font size, device scaling information,
default backends, caches and optional user-agent stylesheet. The UA sheet is
essential: HTML's normal block, inline, heading and control defaults do not come
from the tag names alone.

Loading markup parses into a fresh DOM before replacing the live DOM. A failure
must leave the old document and its handles usable. Components expand before
cascade so generated descendants participate in ordinary selectors.

The stylesheet set includes the UA sheet, host-provided CSS, document style
blocks and component-scoped sheets. Source order and origin remain explicit;
they must not be reconstructed from unrelated map iteration order.

Full load and reconciled reload have different contracts:

- **Full load:** replaces the DOM and invalidates old element handles.
- **Reconciled reload:** matches compatible keyed/live nodes, preserving handles
  and relevant runtime state. Unmatched nodes are inserted or retired.

HTML parse symbols are scoped to parsing. The returned DOM owns names and
values. Retaining every historical tag/attribute identifier across replacement
would retain obsolete source metadata indefinitely.

### A runtime update

Conceptually, `update_document` does the following. Actual fast paths avoid
stages when their inputs did not change:

```text
publish completed image jobs
advance input clocks, animation, caret, tooltip and scroll-snap state
validate interaction targets after mutations
if settled and no publication is pending: return
consume content, structure, selector and control changes
recompute affected styles and classify differences
advance transitions/keyframes
build or replace boxes if topology requires it
perform incremental layout when its proof succeeds; otherwise full layout
resolve positioned content and visual overflow
settle size-container query changes
follow focused content/caret and apply scroll offsets
paint affected boundaries and replay valid retained commands
finish raster jobs and publish the draw/texture views
trim unreferenced decoded images after all image borrows have ended
```

There are separate notions of **simulation/update input**, **geometry** and
**published painting**. `weva_document_update_geometry` can resolve bounds without
publishing a new draw list. A new host must not treat a geometry-only call as
permission to discard the previous published textures.

`draw_serial` changes when a new draw list is published. An idle update leaves
it unchanged, allowing the host to skip CPU rebuilding/upload work. That does
not mean an overlay can omit drawing the UI into a freshly cleared camera
frame: reuse prepared GPU commands/resources and still submit them as needed.

For a concrete HUD example, consider:

```html
<main class="hud">
  <span id="health">HP {{ Player.Health }}</span>
  <button on-click="UseBandage">Bandage</button>
</main>
```

The host resolves `Player.Health` into text. A refresh changes only the text
node if its rendered value differs, while preserving the original template.
That mutation enters the content invalidation path. Changed line measurements
can require layout; a fixed-size boundary may prove surrounding geometry can
be retained. Paint emits the changed text plus valid reused commands, and the
host synchronizes changed GPU resources when the publication serial changes.
Clicking the button goes through core hit testing and activation, queues an
event, and the host resolves `UseBandage` into game code. The game changes the
health model and requests another refresh. No JavaScript or host-side CSS layout
is involved.

## 5. Ownership and the native boundary

### Core data ownership

- DOM nodes use intrusive `Ref<T>` ownership. Parents own children strongly;
  children refer back to parents without owning them.
- Computed styles own their declaration storage. Inherited reads can reference
  a parent style, whose lifetime must encompass the child style's use.
- Layout boxes refer to DOM/style owners without owning them. Old boxes must
  be retired before those owners disappear or before stale hit testing can run.
- `BoxTree` stores boxes in a reusable `std::vector<Box>`. `BoxId` indices are
  used instead of pointers across allocation. Each box has intrusive sibling
  links, avoiding a separate child-vector allocation for every box.
- Retained text that cannot safely borrow DOM storage uses owned storage.
- Scratch storage retains capacity deliberately. Retaining capacity is distinct
  from retaining live nodes, styles or backend resources.

The source also provides an arena, but the live engine is not accurately
described as "everything is bump allocated." DOM refs, box vectors, style pages,
maps, cached raster pixels and host GPU resources have separate ownership.

### Handles and borrowed views

The ABI uses an opaque document pointer and 32-bit document-local element IDs.
Element IDs are not pointers and are not recycled during that document's
lifetime. Removed/full-load-replaced handles remain invalid; reconciled matches
can retain their IDs. Sparse storage pages can be reclaimed without reusing IDs.
An identical numeric handle in a different document has no transferable meaning.

Most strings use a two-call sizing protocol: return the complete byte count,
write at most the available capacity and terminate when appropriate. Callers must
distinguish missing data from errors where the API supplies a separate status.

Draw vertices, indices and texture pixels are document-owned borrowed views.
Read, copy or upload them before an operation that can replace their storage;
do not retain their raw pointers indefinitely. Persist host GPU objects keyed
by resource IDs and versions instead. Null documents and stale element IDs are
handled by the ABI. A destroyed non-null document pointer is still invalid C++
memory; null/stale-element tolerance is not a use-after-destruction guarantee.

### Backend lifetime

Callback tables are copied, but their `user_data` still refers to host-owned
state. That state must stay alive while callbacks may run and while old-owned
resources are being released. Replacing a renderer releases its resources
through the previous renderer; replacing fonts invalidates glyph identities.

Reference assignment also has an ownership trap: the source reference may be
inside the object being replaced. Capture/retain or detach the source before
releasing that object. Clearing a reference should clear its pointer before
destructor callbacks can observe it. These are general C++ lifetime rules,
not special UI behavior.

The C ABI is versioned. Additive entry points bump the minor; incompatible
layouts require a major change. Unity declarations are generated from the
header rather than maintained by hand. Keep each boundary POD/C-compatible;
do not pass STL containers, exceptions or engine objects across it.

## 6. Parsing, DOM and templates

The HTML tokenizer handles tags, attributes, comments, raw/RCDATA text and
character references. Parsing normalizes fragments and handles a useful subset
of HTML recovery and tree construction. It is not the complete HTML5 browser
parser. Duplicate attributes keep their first value; template contents are inert.

Important distinct storage includes:

- text's current rendered data;
- text's original template source;
- a control's content/default attributes;
- a control's live edited state and dirty flags;
- inert template contents versus instantiated live descendants.

If the first binding substitution destroys the original `{{ path }}` template,
future refreshes cannot work correctly. If a form edit overwrites the default
attribute rather than live state, reset/default/dirty semantics become wrong.

DOM mutation notifications bubble to the owner. They feed style invalidation,
binding changes, handle registration/retirement and form normalization. Keep
observer dispatch safe when callbacks remove or replace the subtree involved.

Weva's component system uses `<template id="card">` and a `<card>` instance,
with `<slot>` projection. It expands markup, stamps scope markers and rewrites
component selectors, including supported `:host` forms. Projected light DOM
retains its own scope identity. This is a template/component facility, not a
complete browser Custom Elements or Shadow DOM implementation.

## 7. CSS compilation, cascade and values

### Parsing and matching

CSS tokens and rule grammar are handwritten. Selectors compile to compounds,
combinators, attribute operators, pseudo classes and specificity data.
Matching includes IDs/classes/tags, attribute comparisons, descendant/child/
sibling relationships, structural selectors, `:is`, `:where`, `:not`, `:has`
and interaction/form state. State is supplied by the interaction model.

Compile indexes and dependency information instead of matching every rule
against every element on every update. Weva records relevant selector inputs,
state reach and shareable match shapes; unsafe contextual cases disable sharing.
`:has`, ancestor/sibling relationships, positional filters and scope roots make
invalidation substantially harder than class/ID matching alone.

### Cascade order

Each candidate declaration carries origin, importance, layer, specificity,
scope proximity, source order and inline/in-rule ordering information. Correct
cascade is a comparator over these axes, not simply "largest specificity wins."
Important declarations reverse normal layer/origin precedence. `revert` and
`revert-layer` require retaining enough provenance to recover earlier winners.

The property registry maps common property names to stable integer IDs and
provides initial/inherited metadata. Custom properties use a separate map.
Computed styles store explicitly owned values in compact slots with stable
16-string pages, occupancy/importance bitsets and parsed-value caches.

Inherited and initial values are generally read lazily. Materializing every
registered initial value in every element would do large amounts of redundant
string work. Lazy reads require correct parent lifetimes and special handling
of explicit inheritance and inherited computed font/line-height values.

### Value resolution

Retain the distinction between specified syntax, computed values and used
geometry. Parse reusable syntax once; resolve percentages and relative units
against the current context when needed. Never cache `50%` as one absolute
number without the containing-size dependency in the key.

Supported facilities include shorthands, logical properties, CSS-wide keywords,
custom variables with cycle detection, `calc/min/max/clamp`, typed `attr`, host
`env` values, modern color parsing and multiple color spaces for supported
operations. Color output ultimately targets sRGB. Supported parsing does not
imply every paint operation uses every requested color interpolation space.

Conditional/scoped rules include `@media`, `@supports`, `@layer`, nesting,
`@scope`, `@property`, `@container`, `@keyframes` and `@font-face` subsets.
Size container queries are evaluated from layout. Changed query results restyle
the affected descendants and relayout until settled, with bounded iteration.
Style queries, scroll-state queries and container-relative units are outside
the documented current subset.

Stylesheet URLs need their own source base. The document base alone cannot
resolve images/fonts/imports correctly inside a linked or imported stylesheet.
`@font-face` metadata is exposed to the host, which obtains and registers faces.

## 8. Box construction and layout algorithms

### DOM to boxes

DOM and box trees are different. `display:none` produces no rendered subtree;
`display:contents` can suppress an element's own box while keeping descendants.
Generated content and anonymous wrappers introduce boxes with no DOM element.
Inline/block mixtures require anonymous block wrappers and block-in-inline
splitting. A single element can therefore correspond to multiple fragments.

Keep geometry in double precision and define coordinates explicitly. Weva boxes
hold border-box geometry relative to their parent's content origin. Empty
optional sizes/offsets represent `auto`, which is not the same as zero.

### Block flow

Resolve the box model, determine available inline width, lay out in-flow
children, then finalize automatic block size and constraints. Percentage padding
and margins resolve against containing-block width on all sides. Content-box
and border-box sizing differ in whether padding/border are added to an authored
size. Margin collapse is a dedicated algorithm: positive/negative adjoining
margins cannot be handled by simply adding them.

Floats, clearance, shrink-to-fit, replaced images, intrinsic width keywords,
aspect ratios and containing-block changes are part of layout, not paint.

### Inline formatting

Flatten inline content into items while preserving source box/style identities.
Build breakable tokens/fragments, measure with the same shaping/spacing rules
used for drawing, and form lines within the available region. Preserve the
different whitespace/break behaviors of `normal`, `nowrap`, `pre`, `pre-wrap`,
`pre-line` and related values. CJK breaks, soft hyphens, tabs and long-word
fallbacks need their own rules.

Each line has ascent/descent/leading and inline box edges. Atomic inline blocks
are laid out recursively and participate in baseline alignment. Bidi levels
are resolved logically, then fragments are placed in visual order. Justification,
ellipsis and decorations consume the resulting line data.

### Flexbox

Collect in-flow items, resolve order/basis/grow/shrink and hypothetical main
sizes, form lines, distribute free space and resolve cross sizes/alignment.
The flexible-length algorithm is iterative:

```text
calculate remaining main-axis space
distribute positive space by grow factors
or negative space by scaled shrink factors
clamp proposed item sizes by min/max constraints
freeze items that violate constraints
repeat redistribution over unfrozen items
```

Automatic minimum sizes, intrinsic contributions, wrapping, baselines, reverse
directions and imposed cross sizes are necessary for normal UI correctness.
Simply dividing the remaining width by flex-grow is insufficient.

### Grid

Parse track lists, line names/areas, repeat/minmax/fractional sizing and auto
placement. Compute min/max intrinsic contributions over spans, size tracks,
distribute remaining space and lay out items in their final areas. Indefinite
sizes, percentage feedback, aspect ratios and stretch can require more than
one stage.

Subgrid receives the parent's spanned tracks and gaps, adjusts them for its own
edges and prevents growth of implicit tracks in the subgridded axis. Parent
track handoff must belong to one tree and one child-layout call. A process- or
thread-lifetime map keyed only by recyclable `BoxId` can leak geometry into a
later document. Supported layout reuse must preserve this constraint.

### Other formatting contexts

The core also has table layout and collapsed-border conflict resolution,
balanced multi-column layout and partial orthogonal writing-mode layout.
These are real algorithms with their own intrinsic sizing and baseline rules,
not aliases for flex/grid. Advanced fragmentation and full vertical text
behavior remain limited.

Absolute/fixed layout resolves containing blocks and insets after normal flow;
sticky geometry depends on scroll constraints. Transforms, filters and some
other properties can establish containing blocks. Positioning and hit testing
must use the same accumulated coordinate/clip model as painting.

## 9. Incremental updates and performance architecture

Weva classifies differences as `None`, `Paint`, `Layout` or `Boxes`. Structural
changes are more expensive than geometry changes; paint-only changes retain
box topology. Unknown dependencies conservatively take a broader path.

Mutation/style queues identify affected elements. Cascade can reuse matches
when selector inputs are unchanged. Time advancing an animation does not by
itself require recascading an unchanged document.

Incremental layout uses guarded transactions. It indexes element/style owners,
parent constraints, intrinsic exports, baselines, containing-block escapes and
other dependencies. A candidate subtree is rebuilt/reflowed in scratch storage.
It is committed only after its exported geometry and dependencies prove that
retaining surrounding content is safe. A failed proof uses normal layout.

Examples of eligible reuse include fixed-size content boundaries, unchanged
definite grid slots, certain edge-only changes and constrained modal changes.
Intrinsic/wrapping/height-dependent layouts require stronger proofs or broader
work. This is why a local DOM change cannot always be assigned a constant cost.

Paint reuse similarly validates the full incoming context: clips, transforms,
filters, fonts, semantic ancestors and resource versions. Box-ID equality alone
is insufficient after storage recycling. Replayed commands must retain every
referenced texture and restore the same outgoing render state as a fresh walk.

Implement the complete correct path before these optimizations. Keep it as a
reference and compare retained/incremental results against a fresh full pass
after adversarial mutations. Allocation guards should protect selected warm
paths; "an idle update allocates nothing" does not mean every mutation does.

## 10. Fonts, shaping, Unicode and editing

The core supplies text layout and Unicode logic but delegates actual font
faces, glyph metrics, shaping and rasterization. Its font interface asks for:

- face load/metrics;
- code point to glyph mapping;
- glyph metrics and bitmap coverage, optionally RGBA color glyphs;
- shaped glyph sequences with advances and offsets;
- UTF-8 byte cluster offsets back to the source;
- weight/style variants and host family/fallback registration.

Shaping is not equivalent to adding character widths. Ligatures can join
characters; combining marks can have zero advance and nonzero offsets; scripts
can reorder; fallback runs can change faces. All measurement, line breaking,
caret placement, selection and paint must agree on those decisions.

The core resolves paragraph bidi levels with ICU and places line fragments in
visual order. The host shapes each directionally coherent run. Unicode grapheme
boundaries support safe editing, but graphemes, glyphs, code points, UTF-8 bytes
and UTF-16 code units remain different units. ABI cluster/selection conventions
must be followed explicitly instead of assuming one character equals one byte.

Godot uses TextServer. Unity uses FontEngine plus host shaping code for the
supported Arabic/Indic and OpenType behavior; it is not an embedded HarfBuzz
backend. Font byte availability matters to Unity substitutions. A different
C++ host can implement `FontInterface`/the C callback table using its own mature
font stack; that is an adapter design choice, not a library already bundled
inside the core.

Glyphs are cached by face, glyph and quantized size and packed into an RGBA
shelf atlas, initially 512×512 by default. Atlas pixels are allocated lazily,
empty glyphs have a small separate cache, and uploads occur when dirty.
The current fixed atlas can return no slot when full. A new implementation
should deliberately design multi-page/growth/eviction behavior rather than
assuming atlas capacity is unlimited or that UVs survive repacking.

Editing includes focus, selection, caret/blink, movement/deletion, word and
grapheme boundaries, clipboard integration, undo/redo and IME preedit/commit.
Preedit is temporary state; committing it must not insert the same text twice
through both composition and ordinary text-input events. OS candidate-window
coordinates must be transformed from the actual caret to host screen space.
Mixed-direction visual caret behavior and some script coverage remain limited.

## 11. Painting, CPU rasterization and GPU submission

Painting walks the laid-out tree in paint/stacking order and emits geometry,
textures and effect commands. Hit testing walks the relevant order in reverse.
It is not valid to hit test DOM insertion order when z/order/positioning change
what the player sees.

Core output consists of vertices with position, linear RGBA and UV coordinates,
32-bit triangle indices, texture IDs, scissor rectangles, a draw kind, relevant
effect metadata and blend mode. Important draw kinds are:

| Kind | Host responsibility |
|---|---|
| Geometry | Upload/reuse the mesh and draw with optional texture and clip |
| Rounded rectangle | Use the supplied tessellation, or the analytic rounded-box data for suitable pixel coverage |
| Backdrop filter | Read what has already been drawn, filter it and composite within the supplied shape |

The core performs substantial CPU paint work. Gradients, shadows, background
image layers, supported masks and blurs can become raster textures. "The host
renders triangles" therefore does not mean paint has zero CPU raster cost.
Backdrop filtering is special because its input is the host's destination image.

Common geometry paths include rounded rectangles, antialiased edge coverage,
border geometry and glyph quads. Background operations handle gradient layers,
image positioning/repeating, object fit/position and supported filters. Downscale
image filtering uses premultiplied-alpha area integration; enlargement uses
bilinear filtering. Some border-image sampling has a different, narrower path.

Independent prepared raster jobs/rows can use a small bounded fork-join worker
set. They operate on owned/prepared inputs, do not call host font/asset APIs,
and join before publication. Byte-equivalence tests compare serial and parallel
output. Nested jobs avoid multiplying worker counts. This is not permission
to mutate the DOM or call public document functions concurrently.

Two distinct raster caches matter:

- **Per-document `TextureCache`:** keys contain the complete raster inputs;
  tracks use during the paint pass; releases unused host texture handles.
- **Shared CPU raster LRU:** process-wide immutable pixel buffers, default
  32 MiB target, allowing screen recreation to reuse eligible pixels without
  retaining host GPU texture handles. Its eligibility and key must include
  all source/resource/context dependencies.

Each published image has its own resource identity so evicting and rereading
the same URL cannot accidentally recover stale filtered pixels. Unrelated image
arrivals should not invalidate every existing icon's raster cache.

Color contracts are explicit: core vertex colors are linear; image/gradient
texture bytes are sRGB. Unity's camera render path and gamma-composited canvas/
offscreen paths can differ. The implementation does not supply complete isolated
opacity groups or full Chrome compositing/blend-mode behavior in every host.

The software renderer exercises the same command model without a game engine.
It is useful for deterministic tests and isolating host raster differences.
Agreement between two Weva backends does not establish Chrome conformance.

## 12. Assets, image loading and cache policy

An asset-reader callback translates resolved URLs into bytes. Ordinary files,
Godot `res://`/packaged resources and Unity packaged assets use that same core
decoder boundary. Schemes being preserved by URL resolution do not imply that
the engine contains an HTTP loader. Hosts decide which assets they can read.

PNG and JPEG are decoded in the core. Async image decoding is opt-in. The host
reader still runs on the document thread; workers receive owned encoded buffers,
decode them, and publish results back at an update boundary. A generation owns
queued payloads; weak scheduling tickets prevent cancelled generations from
being held alive by an unrelated busy worker.

Current admission is bounded to four outstanding jobs per generation; updates
admit/publish at most two each. Live stores lease the shared two-worker decoder
pool. Cancelling a generation does not join a running decoder; destroying the
last lease retires workers before a native module can unload. These are different
lifecycle operations with different costs.

Decoded image retention targets 64 MiB charged storage and 1,024 entries per
document. Charges include vector capacities, sampling tables, URL storage and
estimated bookkeeping. Live box references are pinned even above the target.
Least-recently-used unreferenced entries and inactive failed-source history can
be trimmed. Trimming occurs after all layout/raster borrows finish, including
geometry-only paths, and must preserve published draw textures.

These targets are not an overall process memory cap. Individual encoded/decode
peaks, active working sets, raster caches, allocator spare pages and host/GPU
resources are separate. A reimplementation should expose useful accounting for
each owner rather than interpreting one RSS graph as a complete leak diagnosis.

## 13. Forms, input, events and binding

### Input and controls

Hosts translate pointer coordinates, buttons/modifiers, wheel, key transitions,
text input, touch and IME into the native API. Shared behavior such as key-repeat
timing, double clicks, navigation chords and wheel conventions belongs in the
core, so Unity and Godot do not implement conflicting answers.

The interaction owner tracks hover chains, active press targets, focus,
captures/dragging, scrolling, open selects, modal/top-layer state and editing.
Removing or disabling a target must cancel or adjust those states before they
are dereferenced on the next event or frame. Physical button state and logical
UI capture state are different; clearing a stale gesture must not invent a new
press on the next move.

Form semantics include live/default values, check/radio/select state,
disabledness/inertness, form ownership, validation, range/number constraints,
reset/submission and typed/temporal value helpers. A recognized input type or
validated date value does not imply a native OS picker. The authored support
matrix and actual host acceptance tests remain necessary.

Events are queued, then drained by the host. Event attributes name game handlers;
the core does not execute controller code or JavaScript. Reentrant handlers can
hide/reload/destroy UI, so hosts snapshot/validate ownership and stop dispatch
from an old tree. Clipboard, system IME and OS cursor changes remain host work.

### Data bindings

The core asks a small resolver for text at a path and optionally list count.
It implements text/attribute interpolation, `data-class-*`, boolean attribute
presence and template repetition. `data-each="Quests as quest"` expands a list;
`data-key` identifies rows; `$index` is row position. Unique keys allow moves
and refills without destroying focus/selection inside unchanged rows.

Host adapters resolve actual objects: dictionaries/Variants in Godot, and
dictionaries/lists/reflected `[UIBind]` controller roots in Unity. Two-way models
read core control values and write them back through the host's conversion and
writer policy. Programmatically pushing an unchanged value must not reset the
caret or pretend a change event occurred.

Two separate cache inputs matter: topology and model metadata. Adding
`data-model` to an existing input changes model selection without adding an
element. The model-selection version therefore includes both, and cached handles
must be discarded when switching documents even if their numeric versions match.
Do not make these caches depend on a render serial: data can change before paint.

### Animation

Transitions and CSS keyframes operate on retained style values. Timing supports
cubic-bezier and step curves, delays, duration and the implemented animation
state. `interpolation.cpp` mixes numbers, lengths, colors, transforms, filters,
shadows and shapes; anything else switches halfway. A changing value is classified for
paint/layout invalidation just like an authored mutation. This is not a general
GPU animation/compositor independent of main-thread layout.

## 14. Building another host around the existing core

This is the most direct route when the existing semantics are suitable. Build
`weva` with tests/tools disabled for the consumer, or package its native SDK.
Use the C ABI for a stable boundary; direct C++ interfaces are useful inside
one coherent build but are not the same compatibility promise.

Illustrative embedding configuration:

```cmake
set(WEVA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(path/to/weva weva-build)
target_link_libraries(my_ui_host PRIVATE weva)
```

Do not build your own selector/cascade/layout implementation in the host merely
to translate a missing effect or input event. Add shared behavior to the core,
then translate only the platform-specific service.

A host needs to implement these contracts:

| Contract | Implementation work |
|---|---|
| Fonts | Faces/families/fallbacks, metrics, shaping clusters, raster coverage, variants; release backend state at a safe lifetime boundary |
| Assets | Resolve/read the host's resource format; preserve stylesheet source bases; deliver correct complete byte lengths |
| Input | Coordinates, buttons, key/text separation, modifiers, IME, clipboard, focus loss and timing |
| Graphics | Texture IDs, GPU resource ownership, triangle upload, clipping, supported effects and color-space handling |
| Bindings | Path lookup/count/writeback into the game's data model |
| Events | Drain queued events, dispatch handlers, handle reload/destruction safely |
| Lifecycle | Hidden preparation, resize/DPI changes, document reload, native unload and cancellation |

The shipped hosts normally consume the collected draw list; they do not install
the optional core-driven render callback table. That callback table is another
valid integration mode, used by the software-rendering path. Choose one clear
resource ownership model instead of accidentally driving both.

Minimal lifecycle pseudocode, omitting the application's concrete backends:

```cpp
weva_config config{};
config.viewport_width = 1280;
config.viewport_height = 720;
config.device_pixel_ratio = 1.0;
config.root_font_size = 16.0;
config.use_user_agent_stylesheet = 1;

weva_document_t ui = weva_document_create(&config);
// Check creation/status results. Install your fonts, assets and bindings.
// Load HTML and CSS through load_html / set_css (explicit byte lengths).

// Each application tick:
// 1. Translate pending host input into core calls.
// 2. Refresh bindings if the data model changed.
// 3. update(ui, dt), then drain/dispatch events with lifetime checks.
// 4. When draw_serial changes, read textures and draws and update GPU objects.
// 5. Submit prepared UI draws in the host's correct render pass.

// Borrowed views are consumed before another mutating update.
// Destroy the document while its backend user_data is still valid.
weva_document_destroy(ui);
// Release remaining host-owned GPU objects and backend state.
```

For Unity, inspect `NativeDocument`, `UnityFontBackend`, `NativeInputFeed`,
`NativeBindings`, `NativeDocumentRenderer`, `WevaDocument` and the URP feature.
For Godot, inspect `weva_node.cpp`, `godot_font.cpp` and the installed scene tests.
An external host is a separate consumer; its SDK must be identified and
rebuilt/qualified explicitly. A local core receipt does not update its native pin.

## 15. Independently reimplementing the engine

Treat the following as a proposed implementation order, not a claim that the
present engine was built in exactly these steps:

| Stage | Build | Acceptance criterion |
|---|---|---|
| 0 | HTML/CSS fixtures, synthetic font backend, layout dumper and Chrome capture tool | You can compare the same document, viewport, defaults and metrics |
| 1 | Ownership, DOM, handles, mutation notifications and parsers | Temporary source buffers can die safely; stale handles stay invalid |
| 2 | Property registry, selector AST, cascade and computed values | Specificity/origin/layer/inheritance tests agree with Chrome |
| 3 | Box building and block/inline layout | Anonymous boxes, margins, line wrapping and intrinsic sizes match |
| 4 | Flex/grid plus positioning/overflow | Constraints, wrapping, span sizing, containing blocks and clipping match |
| 5 | Basic paint, software backend and real font adapter | Deterministic pixels and host-rendered geometry are both correct |
| 6 | Input, focus, forms, editing and IME | Stateful event traces match the reference and real host use works |
| 7 | Binding/templates/components and asset lifecycle | Keyed moves, source replacement, disposal and failures are safe |
| 8 | Effects, richer layout, animation and conditional CSS | Each supported subset has scoped oracle and host tests |
| 9 | Incremental style/layout/paint, bounded caches and preparation | Optimized output equals the complete path after mutation sequences |
| 10 | Target hardware qualification and packaging | Real exported/player builds, correct notices and reproducible identities |

For a narrower game UI engine, explicitly choose a smaller surface. Block,
inline, flex, scrolling, reliable text and ordinary controls can be useful before
tables, subgrid, advanced selectors or rich filters. Publish that subset instead
of silently accepting unsupported values and displaying something unrelated.

Keep a correct slow path permanently. It is a powerful oracle for later local
updates, but Chrome remains the external behavior reference. Reusing the same
wrong helper in both "fast" and "reference" paths can make both agree incorrectly.

## 16. How Weva verifies correctness

### Core tests and sanitizers

The native suite covers parsing, CSS, layout, forms, input, fonts, images,
painting and ABI contracts. Standalone executables pin selected allocation,
retention, geometry and lifecycle properties. GCC/Clang builds use the same
source. ASan/UBSan runs catch memory/undefined behavior; intentional positive
controls verify that instrumentation actually detects known errors.

Leak detection and reachable retention are different. A cache can grow forever
while every byte remains reachable, so an unreachable-leak sanitizer alone is
insufficient. Byte counters, cache/owner snapshots and repeated lifecycle tests
supplement sanitizers. Counter scope must be stated: requested C++ allocation
bytes are not RSS, allocator committed pages or GPU memory.

### Chrome layout oracle

Tracked HTML/CSS captures contain viewport, reference browser, font/default
configuration and element rectangles. The dumper runs the same fixture through
Weva. Comparison aligns visible elements and checks `x/y/width/height`, rejecting
missing captures, crashes and unmatched visible elements. The current gate's
ceiling is 1.5 CSS pixels; explicit known-gap files are the permitted exceptions.

Synthetic font faces make metrics reproducible. Chrome receives the matching
faces, a documented UA overlay and line-height normalization for this mode.
That isolates layout algorithms from different installed font renderers. It is
not a blanket claim that arbitrary real-font output is within that same ceiling.

### Stateful Chrome checks

Separate scripts compare behaviors across sequences: forms, sanitization,
selection, keyboard activation, disabledness, focus, validation, styling and
other interactions. A single screenshot cannot verify event order or editing
state. The recorded known IME exception stays visible as an exception.

### Full versus incremental

Mutation corpora exercise retained updates and compare them with fresh complete
evaluation. Include inherited values, custom properties, sibling/ancestor
selectors, reordering, changed intrinsic content, removed nodes and recycled
box storage. A fast path must be rejected when it cannot prove its dependencies.

### Host and rendered tests

Godot tests exercise the extension, fonts, Unicode safety, input, live scene
behavior, addon installation and exported debug/release games. Unity EditMode
tests cover wrappers, fonts, bindings, input, tooling and component lifecycle;
player tests cover actual graphics/resource/asset/binding behavior in the named
Windows Mono development configuration. Other configurations require their own
qualification.

The software/Godot backend comparison isolates command translation and
rasterization. Chrome captures provide the separate external behavior reference.
Inspect actual renders when changing visuals rather than trusting only numerical
assertions or generated file existence.

### One local gate and reproducible receipts

`check.sh --release` runs tooling tests, builds, CTest, sanitizer controls,
tracked Chrome layout, live Chrome behavior, ID/asset checks, Unity plugin
checks, Godot text/backend/install/export checks and scene tests. Unity editor
and player suites are additional installed-engine invocations. Release mode
requires its gates instead of silently turning missing installations into passes.

Receipts record exact source/binary hashes, compilers, runtime/browser identities,
counts, exceptions, commands and evidence. Old receipts are immutable historical
results. A passing run of yesterday's DLL is not evidence for today's source;
native build metadata checks make that distinction explicit.

Useful entry points:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure --no-tests=error

# Separate Clang build, not a timing configuration:
cmake -S . -B build-asan -G Ninja -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=Release -DWEVA_SANITIZERS=ON
cmake --build build-asan
ctest --test-dir build-asan --output-on-failure --no-tests=error

# Fully provisioned Linux/WSL environment; see qualified runtime requirements:
bash check.sh --release
```

These commands explain the build flow. The full gate additionally needs its
Chrome, fonts, Godot editor/templates and host build configuration. Read
[AGENTS.md](../AGENTS.md) and the named latest receipt for the exact qualified
environment rather than substituting unqualified stock runtimes silently.

## 17. Performance measurement and known limits

Performance has several separate stages: cold application launch, cold core
creation, HTML/CSS parse, binding refresh, style, box construction, layout,
CPU paint/raster, host resource synchronization, GPU execution and presentation.
Report which boundary was measured.

For example, the matched layout benchmarks time a style mutation plus geometry
update/bounds read in Weva against the same mutation plus
`getBoundingClientRect()` in Chrome. They deliberately exclude paint and GPU
work on both sides. A full Weva update including CPU raster is not comparable
to a browser timing that stops before paint.

Separate warm/idle HUD work from opening a new screen or building blurred
backgrounds. Test realistic fonts, images, input and game load on target hardware.
Prewarming can move CPU work and resource synchronization to a loading phase;
it does not prove first-use GPU execution or driver compilation has finished.
Keep paired controls, sample counts, build identities and concurrent load in the
receipt. See [performance tooling](../Tools/performance/README.md).

Current boundaries to preserve in any accurate description include:

- browser-subset HTML recovery and omitted script/media/embedded web features;
- incomplete vertical/complex text behavior and host-specific shaping/color emoji;
- partial masking/filter/opacity group and blend-mode semantics;
- fixed glyph atlas capacity and finite retained-cache policies;
- no OS accessibility tree merely because `aria-*` attributes are stored;
- incomplete physical IME/gamepad/touch acceptance and platform qualification;
- live image working sets/decode peaks outside the retention target;
- unassigned historical process growth in an external host, despite passing scoped newer controls.

The last completed pre-cleanup checkpoint is the
[parser-memory receipt](verification/parser-memory-20261101.md): 21 GCC and
23 Clang sanitizer CTest suites; 809,530/809,524 main checks; 341 Chrome layout
captures within the configured ceiling; 69 passing behavior scripts and one known
IME exception; Unity 259 editor passes plus two inconclusive and Mono player 7/7.
These are historical, named-build results. The [ownership cleanup receipt](verification/deep-cleanup-20261208.md) records
the newer ABI 0.46 changes: 22 GCC / 24 sanitizer suites, the additional
49-check ownership suite, 262 Unity editor passes plus two inconclusive, and
the same passing Chrome/player coverage. The historical main-suite counts
remain unchanged; they do not include every standalone regression executable.

## 18. Reading order for implementation work

Start with [the C ABI](../libweva/include/weva_c.h),
[ownership conventions](CONVENTIONS.md) and
[DOM](../libweva/include/weva/dom.h). Then follow
[computed styles](../libweva/include/weva/computed_style.h),
[cascade](../libweva/include/weva/cascade.h),
[box building](../libweva/include/weva/box_builder.h),
[block layout](../libweva/include/weva/block_layout.h),
[inline layout](../libweva/include/weva/inline_layout.h),
[incremental layout](../libweva/include/weva/incremental_layout.h),
[painting](../libweva/include/weva/paint.h),
[fonts](../libweva/include/weva/font_interface.h) and
[rendering](../libweva/include/weva/render_interface.h).

Read tests alongside each subsystem. They contain the concrete edge cases that
an architectural diagram leaves out. Use [the detailed architecture](ARCHITECTURE.md)
for additional contracts and [the authoring guide](../Packages/com.wevaui/Documentation~/AuthoringGuide.md)
for examples of what an application expects from those contracts.
