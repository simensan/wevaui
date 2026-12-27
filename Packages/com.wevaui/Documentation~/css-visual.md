# CSS — Visual

[← Back to index](index.md) · [← Supported CSS](supported-css.md)

Box decoration and effects: backgrounds, borders, shadows, gradients, filters,
and masks.

## Backgrounds

- `background-color`.
- `background-image`: `url(...)`, `linear-gradient(...)`,
  `radial-gradient(...)`, `conic-gradient(...)`, and repeating gradients.
  `image-set()` and `cross-fade()` are not painted by the current core.
- `background-size`, `background-position`, `background-repeat`, and
  `background-clip: text` for gradient text (see [Text & Fonts](text-and-fonts.md)).
  The gradient spans the element's box, as in Chrome: on a wide heading a short
  text shows its first part only, so give the heading `width: fit-content` or
  `display: inline-block` to run it through the text.
  Other background origin/clip boxes are not implemented beyond the default
  border-box behavior.
- `background-blend-mode`: every mode. Layers blend in sRGB against lower image
  layers and the element's background color. Short mode lists repeat.
- Gradient interpolation uses premultiplied **sRGB**. An `in oklab` or other
  interpolation clause is parsed but does not change the gradient's space.
- `background-attachment: fixed` positions against the viewport;
  `local` moves with the element's scrolled content.

`background-position` / `background-size` / `background-repeat` are honored on
gradient layers too (the gradient box is the background positioning area sized
by `background-size`, per CSS Images 3): `no-repeat` clips outside the tile,
`repeat` wraps. These operations apply to linear, radial and conic gradients
through the shared background rasterizer.

Decoded image/background layers use area filtering when shrinking and bilinear
filtering when enlarging, in premultiplied sRGB. Transparent source colors do
not bleed into visible edges. `image-rendering` is not implemented. Border-image
slices use bilinear filtering that stays inside the slice. An image is as sharp as its source on a box of
up to 4096 pixels a side (3072 when both sides are that large); a gradient's hard
edges are up to a pixel or two soft on a box wider than 1024.

## Borders

`border-*` longhands and shorthand. Ordinary box borders currently paint as
solid strips, with inset/outset color shading; `none` and `hidden` suppress them.
Dashed/dotted and other styled borders have specialized support in collapsed
tables, not ordinary boxes. Per-corner
`border-radius`, including the elliptical slash form. `border-image`
takes a URL or a gradient, with CSS slice, width, outset, fill and repeat
settings, and `border` resets it. Slice numbers refer to source-image pixels, not
Unity Sprite border metadata.
Uniform rounded borders at or below 1 CSS pixel retain antialiased coverage,
including fractional border widths.

## Effects

- `opacity` creates an isolated transparent group below one and composites its
  contents once. Overlapping children retain their individual paint alpha.
  Zero-opacity subtrees emit no paint.
- `box-shadow` with spread and `inset`. (Heavy multi-shadow boxes are among the
  most expensive painters.)
- `transform`: `translate(x,y)`, `translateX/Y`, `scale(s)`, `scale(sx,sy)`,
  `rotate(deg)`, `skew(...)`, `matrix(...)`, plus the `translate`/`rotate`/
  `scale` longhands and `transform-origin`. 3D-transform properties
  (`perspective`, `transform-style`, `backface-visibility`) have no 3D paint
  path; perspective can still establish a containing block for positioning.
- `filter`: `blur()`, `brightness()`, `contrast()`, `grayscale()`, `opacity()`,
  `saturate()`, `hue-rotate()`, `invert()`, `sepia()`, `drop-shadow()`.
  Color filters apply through the subtree. Blur currently affects the box's
  background, leaves its children sharp, and omits the box's border/shadows.
  Drop shadows use the border-box shape rather than the content's alpha shape;
  an element that paints nothing but text has none (use `text-shadow`).
  SVG `url(#id)` filter references are not implemented.
- `backdrop-filter`: blurs/adjusts the content behind the element. The backdrop
  copy is refreshed from the current color target before each composite so it
  includes earlier-painted UI in the same frame. Filter `opacity()` scales the
  sampled alpha; element opacity applies once to its completed group. A group's
  own filter reads its parent backdrop, while descendant filters read the local
  isolated surface. The Unity host supports these nested roots; consult the
  Godot host guide for its renderer-specific dependency limits.
- `clip-path`: `inset()`, `circle()`, `ellipse()`, and `polygon()` clip the
  element and its descendants through core geometry, and what is cut away takes
  no pointer events. An empty shape hides the element. `xywh()`, `path()`,
  `shape()`, and SVG references are not implemented. Polygon fill-rule keywords
  are not distinguished, and rounded inset parsing supports only simple forms.
- `mask`, `mask-image`: gradient and decoded URL layers can mask the background
  raster, with alpha/luminance coverage and per-layer size, position and repeat.
  This is partial masking: borders, text and descendants are not masked, and
  mask layers combine by addition; `mask-origin`, `mask-clip` and
  `mask-composite` do nothing. Use `clip-path` for supported subtree shapes.

## Color & compositing notes

- Core vertex colors are linear and image/gradient textures contain sRGB bytes.
  Unity's camera pass blends in linear space; offscreen pages and Godot's canvas
  blend in gamma space. Translucent edges can therefore differ between paths.
- Unity's `mix-blend-mode` provides GPU states for multiply, screen, darken and
  lighten; other modes draw normally. Godot uses multiply or additive
  approximations for a few modes. Neither host provides full Chrome blend-mode
  parity or isolated blend groups. An element with both a mode and an `opacity`
  fades draw by draw, so shapes that overlap within it show through each other.
  This is separate from background blending, which the shared core rasterizes.

---

Next: [CSS Text](css-text.md) · [Text & Fonts](text-and-fonts.md)
