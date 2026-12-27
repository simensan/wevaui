# Animations and transitions

[← Back to index](index.md)

CSS transitions animate changed styles; `@keyframes` animations run on the
document's animation clock. Most values move smoothly, as in a browser; the
table below lists what does not.

## Transitions

```css
.button { opacity: 0.7; transition: opacity 0.2s ease; }
.button:hover { opacity: 1; }
```

Use `transition-property`, `transition-duration`, `transition-delay` and
`transition-timing-function`, or the `transition` shorthand. A state/style
change starts the transition without controller code.

## Keyframes

```css
@keyframes pulse {
  from { opacity: 0.4; }
  50% { opacity: 1; }
  to { opacity: 0.4; }
}
.ping { animation: pulse 1s ease-in-out infinite; }
```

The `animation` shorthand and name, duration, delay, timing-function,
iteration-count, direction, fill-mode and play-state longhands are supported.
Additive/accumulating animation composition is not implemented.

Easing runs between two frames, not over the whole iteration; a frame can set
its own `animation-timing-function` for the interval after it. A missing `from`
or `to` is the element's own value, so `@keyframes appear { from { opacity: 0; } }`
fades in to whatever the element says. Frames accept shorthands, logical
properties, `var()`, `attr()` and `env()`, which follow the element while the
animation runs. As in a browser, `!important` declarations in a frame are
ignored. A custom property set in a frame (`--glow: 4px`) is read by the
`var()` calls of that frame only; it does not change the element's own `--glow`.

## Easing and interpolation limits

Easings: `linear`, `ease`, `ease-in`, `ease-out`, `ease-in-out`,
`cubic-bezier(...)`, `steps(...)`, `step-start` and `step-end`.
The multi-point `linear(...)` function is not implemented, including in longhands.

| Values | Current interpolation |
|---|---|
| Numbers and percentages | Numeric interpolation |
| Lengths and angles | Smooth between the same unit, or from a bare `0` |
| Sizes, `inset` sides, margins, padding, gaps, `flex-basis`, `translate` | Smooth between any units, percentages and sums in `calc()`. Not to or from `auto` or another keyword |
| `transform` | Function by function while both lists have the same kinds in the same order, else as matrices; `none` is no effect. A list that needs matrices must not turn or skew before a percentage, and `rotateX()`, `rotateY()` and `rotate3d()` mix only with their own kind |
| `rotate`, `scale` | Smooth, also to and from `none` |
| `filter`, `backdrop-filter` | Smooth when one list begins with the other's functions; `none` is no effect |
| `box-shadow`, `text-shadow` | Shadow by shadow; a missing one grows from nothing. An `inset` shadow does not mix with an outer one |
| `clip-path` | The same shape on both sides; a polygon needs the same number of points |
| `grid-template-columns`, `grid-template-rows` | Lists of plain tracks of one length, including `fr` |
| `z-index`, `order` | Whole numbers |
| `visibility` | Visible all the way while one end is, so a menu that fades out stays until it is gone |
| Colors | Premultiplied sRGB interpolation, not OKLab |
| Other matching comma/space lists | Each item follows these rules |
| Gradients, keywords, everything else | Discrete |

Unsupported or mismatched values switch at the midpoint. Start with opacity,
same-unit dimensions and colors when you need smooth transitions. A property
accepting CSS values does not imply that those values interpolate smoothly.

Browser animation/transition lifecycle events are not dispatched, and the
supported Unity API does not expose browser-style animation state queries.
Use your controller's own state and timing for gameplay actions.
