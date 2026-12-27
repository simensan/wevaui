# Full audit: core, hosts, tools and documents — 2026-12-27

Nine reviews read the whole tree at `017091c4`: parsing, cascade, layout,
painting, text, the C ABI and updates, the hosts, the tools and tests, and the
documents. Confirmed defects were fixed with a test that failed first; where that
was not possible the commit says so. Each commit message states the cause.
Results below apply to this branch, compiler and machine only.

## What was wrong

| Area | Defects with the widest effect |
|---|---|
| Pages that never finished or ran out of memory | An inline element with padding wider than the line and text that may break anywhere; nested flex, grid or table containers; huge grid line numbers, column counts, dash counts and font sizes |
| Freed memory | Boxes, text and elements read after a page change released them; styles of a removed text field kept |
| Cascade | Selectors that gave up after the first ancestor; nested layer order; important custom properties; `var()` in a custom property computed on the wrong element; `@keyframes` and shorthand transitions |
| Layout | Percentage heights and offsets; out-of-flow boxes inside text; auto margins; automatic minimum of flex items; `order` in grids; text beside floats; baselines of vertical text |
| Painting | Overlap order across stacking contexts; opacity with blending; filters applied twice; `border-image` and `mask` shorthands; underlines through nested elements; gradient corners |
| Hosts | Lost wheel notches and clicks; keys sent to several documents; opacity groups at a render scale; nodes above a layered Godot page; fonts kept after their rule was gone |
| Gates | Seven Godot suites never ran; corpus gates passed when they read nothing; Chrome behavior results were captured and not compared |

## What it costs now

The baseline is `017091c4`, measured on the same machine.

| Measurement | Before | After |
|---|---|---|
| Recorded game HUD, 700 updates, instructions (callgrind) | 1,472.8 M | 989.3 M |
| Page of 2,000 elements, memory | 30.1 MB | 24.5 MB |
| Core suite, wall time on 16 cores | 55 s | 14 s |

Scrolling a list of 20,000 rows went from 28.7 to about 1.5 ms per update, and one
of 2,000 rows from 1.26 to 0.21 ms, against the commit before that change.
Instruction counts vary by one to two percent between runs. These are core
measurements: no host frame time was measured.

## Verification

- GCC: 38 CTest entries pass, 5,071,714 checks. Clang with
  AddressSanitizer and UndefinedBehaviorSanitizer: 40 entries pass. MSVC 19.44:
  38 entries pass. All three build without a warning.
- Chrome layouts: samples, hand and harvest corpora within 1.5 px, none excused.
  Chrome behavior: 73 scripts pass, now compared with their recorded answers.
- Small updates against full layouts: 4,763,735 checks over the samples, 0 failures.
- `Tools/weva_fuzz`, new: 145,000 damaged pages without a failure, and 37,000 under
  the sanitizers before the last layout changes.
- Godot 4.7.2, stock Linux editor: 55 suites and 35,771 checks, and the opacity-group
  pictures. The patched editor, the export and the install gates were not run.
- Unity 6000.4.1f1 on Windows, with a plugin built by MSVC: 297 EditMode tests pass
  and two need input files; 12 PlayMode tests pass and two are manual. The render
  tests pass, 12 of 12, in a built Mono player and in a stripped IL2CPP release
  player. Layout inside the editor equals the core's for all 116 sample and hand
  pages, and 47 sample pages were compared with Chrome by eye.
- The samples drawn by the core before and after: 38 of 47 are the same picture. The
  others follow Chrome now: glows and particles that animate, smooth
  `border-image`, conic gradients with hard stops.

This does not replace the full integration checkpoint of
[2026-12-08](deep-cleanup-20261208.md): run `check.sh --release` before a release.

## What existing pages may notice

The [changelog](../../Packages/com.wevaui/CHANGELOG.md) lists every change of
behavior. The largest are overlap order, `var()` inside custom properties on
`:root`, and percentage heights without a definite parent.

## Left open

- Opening an ordinary panel takes the full layout path, and a full layout
  discards all retained paint.
- An absolutely positioned image between two insets is stretched, where Chrome
  keeps its own size. Pages rely on it, so it was kept and documented.
- Floats in the middle of inline text are placed before the line is built. An
  inline-block that holds only blocks has its baseline at the bottom edge.
- Percentage heights inside tables, static positions in right-to-left text, and
  collapsing of several negative margins differ from Chrome.
- A linear search in style transitions, and `--x` inside `@keyframes`.
- Units `vi`, `vb`, `Q`, `svmin`, `lvmax` and `cq*`, and `-webkit-mask` aliases.
- A finger cannot drag a scrollbar or select text; that needs an ABI addition.
- 9 of 3,200 random overlapping scenes still draw in another order than Chrome.
- The core has no way to report which build a host has loaded.
