#include "weva/border_image.h"
#include "weva/css_number.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>

namespace weva {

namespace {

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

std::string_view trim(std::string_view s) {
    while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
    while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
    return s;
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

std::vector<std::string_view> split_ws(std::string_view s) {
    std::vector<std::string_view> out;
    size_t at = 0;
    while (at < s.size()) {
        while (at < s.size() && is_space(s[at])) ++at;
        const size_t start = at;
        while (at < s.size() && !is_space(s[at])) ++at;
        if (at > start) out.push_back(s.substr(start, at - start));
    }
    return out;
}

// The 1-to-4 value shorthand every box property uses: top, right, bottom,
// left, with the usual mirroring.
template <typename T>
void expand_sides(const std::vector<T>& v, T* top, T* right, T* bottom, T* left) {
    if (v.empty()) return;
    *top = v[0];
    *right = v.size() > 1 ? v[1] : v[0];
    *bottom = v.size() > 2 ? v[2] : *top;
    *left = v.size() > 3 ? v[3] : *right;
}

BorderImageRepeat parse_repeat(std::string_view raw) {
    if (iequals(raw, "repeat")) return BorderImageRepeat::Repeat;
    if (iequals(raw, "round")) return BorderImageRepeat::Round;
    if (iequals(raw, "space")) return BorderImageRepeat::Space;
    return BorderImageRepeat::Stretch;
}

// The image at a point of one slice, filtered like other images but never with
// texels of the slice next to it. `x0`..`y1` are the slice's edges.
void sample(const DecodedImage& image, double sx, double sy, double x0, double x1, double y0, double y1, uint8_t* out) {
    const auto along = [](double at, double from, double to, int size, int* first, int* second) {
        at = (to - from < 1 ? (from + to) * 0.5 : std::clamp(at, from + 0.5, to - 0.5)) - 0.5;
        *first = std::clamp(static_cast<int>(std::floor(at)), 0, size - 1);
        *second = std::min(*first + 1, size - 1);
        return std::clamp(at - *first, 0.0, 1.0);
    };
    int x[2], y[2];
    const double fx = along(sx, x0, x1, image.width, &x[0], &x[1]), fy = along(sy, y0, y1, image.height, &y[0], &y[1]);
    double sum[4] = {0, 0, 0, 0};   // by alpha: a clear texel has no colour to add
    for (int j = 0; j < 2; ++j) for (int i = 0; i < 2; ++i) {
        const double weight = (i ? fx : 1 - fx) * (j ? fy : 1 - fy);
        if (weight <= 0) continue;
        const uint8_t* p = image.rgba.data() + (static_cast<size_t>(y[j]) * image.width + x[i]) * 4;
        for (int k = 0; k < 3; ++k) sum[k] += weight * p[3] * p[k];
        sum[3] += weight * p[3];
    }
    for (int k = 0; k < 3; ++k) out[k] = sum[3] > 0 ? static_cast<uint8_t>(sum[k] / sum[3] + 0.5) : 0;
    out[3] = static_cast<uint8_t>(sum[3] + 0.5);
}

// Maps a position along a destination run onto the source slice, according to
// how the edge repeats. `tile` is how long one copy of the slice is here.
//
// `stretch` is the identity scaled; the other three tile. `round` differs from
// `repeat` only in choosing a tile size that divides the run exactly, which is
// what stops a frame's edge ending mid-motif -- the reason the value exists.
// Negative where nothing is drawn.
double source_along(double d, double dest_len, double src_len, double tile, BorderImageRepeat repeat) {
    if (dest_len <= 0 || src_len <= 0 || tile <= 0) return 0;
    if (repeat == BorderImageRepeat::Stretch) return d / dest_len * src_len;
    double start = 0, period = tile;
    if (repeat == BorderImageRepeat::Round) {
        period = tile = dest_len / std::max(1.0, std::round(dest_len / tile));
    } else if (repeat == BorderImageRepeat::Space) {
        const double count = std::floor(dest_len / tile + 1e-9);
        if (count < 1) return -1;
        start = (dest_len - count * tile) / (count + 1);
        period = tile + start;
    } else {
        start = (dest_len - tile) * 0.5;   // one copy in the middle
    }
    double within = std::fmod(d - start, period);
    if (within < 0) within += period;
    return within < tile ? within / tile * src_len : -1;
}

} // namespace

BorderImageWidths border_image_outset(const ComputedStyle* style, double border_top, double border_right,
                                      double border_bottom, double border_left, const LayoutContext& ctx,
                                      double font_size) {
    const std::string_view raw = style ? trim(style->get("border-image-outset")) : std::string_view();
    if (raw.empty() || raw == "0") return {};
    std::vector<std::string_view> sides(4);
    expand_sides(split_ws(raw), &sides[0], &sides[1], &sides[2], &sides[3]);
    const double border[4] = {border_top, border_right, border_bottom, border_left};
    double used[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; ++i) {
        double n = 0;
        if (css_number(sides[static_cast<size_t>(i)], &n)) used[i] = n * border[i];
        else if (const ResolvedLength r = resolve_length(sides[static_cast<size_t>(i)], ctx, font_size, 0.0);
                 r.kind == LengthKind::Length) used[i] = r.pixels;
        used[i] = std::max(0.0, used[i]);
    }
    return {used[0], used[1], used[2], used[3]};
}

bool resolve_border_image(const ComputedStyle* style, const DecodedImage* image,
                          double border_top, double border_right, double border_bottom,
                          double border_left, double box_width, double box_height,
                          const LayoutContext& ctx, double font_size, BorderImage* out) {
    if (!style || !image || image->width <= 0 || image->height <= 0 || !out) return false;
    BorderImage bi;
    bi.image = image;
    bi.outset = border_image_outset(style, border_top, border_right, border_bottom, border_left, ctx, font_size);
    box_width += bi.outset.left + bi.outset.right;
    box_height += bi.outset.top + bi.outset.bottom;

    // ---- border-image-slice, in SOURCE pixels ---------------------------
    //
    // A number is source pixels already; a percentage is of the source's own
    // width or height, which is why the two axes resolve separately.
    {
        std::string_view raw = trim(style->get("border-image-slice"));
        if (raw.empty()) raw = "100%";
        std::vector<double> h, v;
        std::vector<std::string_view> toks = split_ws(raw);
        for (std::string_view t : toks) {
            if (iequals(t, "fill")) {
                bi.slice.fill = true;
                continue;
            }
            double n = 0;
            const bool percent = !t.empty() && t.back() == '%';
            if (!css_number(percent ? t.substr(0, t.size() - 1) : t, &n)) continue;
            // Both lists are filled with the same token stream; each side then
            // takes its own axis's resolution below.
            h.push_back(percent ? n * 0.01 * image->width : n);
            v.push_back(percent ? n * 0.01 * image->height : n);
        }
        if (h.empty()) {
            bi.slice.top = bi.slice.bottom = image->height;
            bi.slice.left = bi.slice.right = image->width;
        } else {
            double t = 0, r = 0, b = 0, l = 0;
            expand_sides(v, &t, &r, &b, &l);   // top and bottom are vertical
            bi.slice.top = t;
            bi.slice.bottom = b;
            expand_sides(h, &t, &r, &b, &l);   // right and left are horizontal
            bi.slice.right = r;
            bi.slice.left = l;
        }
    }
    // A slice cannot eat more than the source has; the spec clamps opposing
    // pairs so they never overlap.
    if (bi.slice.top + bi.slice.bottom > image->height) {
        const double scale = image->height / (bi.slice.top + bi.slice.bottom);
        bi.slice.top *= scale;
        bi.slice.bottom *= scale;
    }
    if (bi.slice.left + bi.slice.right > image->width) {
        const double scale = image->width / (bi.slice.left + bi.slice.right);
        bi.slice.left *= scale;
        bi.slice.right *= scale;
    }

    // ---- border-image-width, in DESTINATION pixels ----------------------
    //
    // A bare number is a multiple of the corresponding border width, which is
    // the default (`1`) and the reason `border: 16px solid transparent` is the
    // whole idiom: the border reserves the space, and the image fills it.
    {
        std::string_view raw = trim(style->get("border-image-width"));
        if (raw.empty()) raw = "1";
        const std::vector<std::string_view> toks = split_ws(raw);
        std::vector<std::string_view> sides(4);
        expand_sides(toks, &sides[0], &sides[1], &sides[2], &sides[3]);
        const double border[4] = {border_top, border_right, border_bottom, border_left};
        const double basis[4] = {box_height, box_width, box_height, box_width};
        const double slice[4] = {bi.slice.top, bi.slice.right, bi.slice.bottom, bi.slice.left};
        double used[4] = {0, 0, 0, 0};
        for (int i = 0; i < 4; ++i) {
            const std::string_view t = trim(sides[static_cast<size_t>(i)]);
            double n = 0;
            if (t.empty() || iequals(t, "auto")) {
                used[i] = slice[i];   // its size in the image
            } else if (!t.empty() && t.back() == '%' &&
                       css_number(t.substr(0, t.size() - 1), &n)) {
                used[i] = n * 0.01 * basis[i];
            } else if (css_number(t, &n)) {
                used[i] = n * border[i];   // a bare number multiplies the border
            } else {
                const ResolvedLength r = resolve_length(t, ctx, font_size, basis[i]);
                used[i] = r.kind == LengthKind::Length ? r.pixels : border[i];
            }
        }
        bi.width.top = std::max(0.0, used[0]);
        bi.width.right = std::max(0.0, used[1]);
        bi.width.bottom = std::max(0.0, used[2]);
        bi.width.left = std::max(0.0, used[3]);
    }
    // Opposing widths cannot exceed the box either, or the two corners would
    // draw over each other and the edges would have negative length.
    if (bi.width.left + bi.width.right > box_width && box_width > 0) {
        const double scale = box_width / (bi.width.left + bi.width.right);
        bi.width.left *= scale;
        bi.width.right *= scale;
    }
    if (bi.width.top + bi.width.bottom > box_height && box_height > 0) {
        const double scale = box_height / (bi.width.top + bi.width.bottom);
        bi.width.top *= scale;
        bi.width.bottom *= scale;
    }

    // ---- border-image-repeat --------------------------------------------
    {
        const std::vector<std::string_view> toks = split_ws(trim(style->get("border-image-repeat")));
        if (!toks.empty()) {
            bi.repeat_x = parse_repeat(toks[0]);
            bi.repeat_y = parse_repeat(toks.size() > 1 ? toks[1] : toks[0]);
        }
    }

    *out = bi;
    return true;
}

void rasterize_border_image(const BorderImage& bi, double dest_w, double dest_h, int tex_w,
                            int tex_h, std::vector<uint8_t>* out_rgba) {
    tex_w = std::max(1, tex_w);
    tex_h = std::max(1, tex_h);
    out_rgba->assign(static_cast<size_t>(tex_w) * tex_h * 4, 0);
    if (!bi.valid() || dest_w <= 0 || dest_h <= 0) return;
    const DecodedImage& img = *bi.image;

    // Clamped HERE as well as in resolve_border_image, because this is a
    // public entry point and a caller that builds a BorderImage by hand --
    // a test, a host, a future shorthand -- should not be able to ask for
    // slices that overlap. Opposing pairs that sum past the source would have
    // the two corners reading across each other, which the sampler's own
    // clamp turns into a plausible-looking wrong picture rather than a crash.
    BorderImage c = bi;
    if (c.slice.top + c.slice.bottom > img.height && c.slice.top + c.slice.bottom > 0) {
        const double k = img.height / (c.slice.top + c.slice.bottom);
        c.slice.top *= k;
        c.slice.bottom *= k;
    }
    if (c.slice.left + c.slice.right > img.width && c.slice.left + c.slice.right > 0) {
        const double k = img.width / (c.slice.left + c.slice.right);
        c.slice.left *= k;
        c.slice.right *= k;
    }
    if (c.width.left + c.width.right > dest_w && c.width.left + c.width.right > 0) {
        const double k = dest_w / (c.width.left + c.width.right);
        c.width.left *= k;
        c.width.right *= k;
    }
    if (c.width.top + c.width.bottom > dest_h && c.width.top + c.width.bottom > 0) {
        const double k = dest_h / (c.width.top + c.width.bottom);
        c.width.top *= k;
        c.width.bottom *= k;
    }

    // The three destination bands on each axis, and the three source bands
    // they come from. The middle of each is what stretches or tiles.
    const double dl = c.width.left, dr = c.width.right;
    const double dt = c.width.top, db = c.width.bottom;
    const double sl = c.slice.left, sr = c.slice.right;
    const double st = c.slice.top, sb = c.slice.bottom;
    const double dest_mid_w = dest_w - dl - dr;
    const double dest_mid_h = dest_h - dt - db;
    const double src_mid_w = img.width - sl - sr;
    const double src_mid_h = img.height - st - sb;

    // An edge is scaled to the border's width before it repeats, and the middle
    // follows the top and left edges, or else the bottom and right ones.
    const auto scale = [](double width, double slice) { return width > 0 && slice > 0 ? width / slice : 0; };
    const auto middle = [](double a, double b) { return a > 0 ? a : b > 0 ? b : 1; };
    const double tile_x[3] = {src_mid_w * scale(dt, st), src_mid_w * middle(scale(dt, st), scale(db, sb)), src_mid_w * scale(db, sb)};
    const double tile_y[3] = {src_mid_h * scale(dl, sl), src_mid_h * middle(scale(dl, sl), scale(dr, sr)), src_mid_h * scale(dr, sr)};

    const double px = dest_w / tex_w, py = dest_h / tex_h;
    for (int ty = 0; ty < tex_h; ++ty) {
        const double dy = (ty + 0.5) * py;
        for (int tx = 0; tx < tex_w; ++tx) {
            const double dx = (tx + 0.5) * px;

            // Which band, and where within it. A negative source coordinate
            // means `space` put a gap here and nothing is drawn.
            double sx = 0, sy = 0;
            if (dx < dl) {
                sx = dl > 0 ? dx / dl * sl : 0;
            } else if (dx >= dest_w - dr) {
                sx = dr > 0 ? img.width - sr + (dx - (dest_w - dr)) / dr * sr : img.width - 1;
            } else {
                if (src_mid_w <= 0 || dest_mid_w <= 0) continue;
                const double within = source_along(dx - dl, dest_mid_w, src_mid_w, tile_x[dy < dt ? 0 : dy >= dest_h - db ? 2 : 1], c.repeat_x);
                if (within < 0) continue;
                sx = sl + within;
            }
            if (dy < dt) {
                sy = dt > 0 ? dy / dt * st : 0;
            } else if (dy >= dest_h - db) {
                sy = db > 0 ? img.height - sb + (dy - (dest_h - db)) / db * sb : img.height - 1;
            } else {
                if (src_mid_h <= 0 || dest_mid_h <= 0) continue;
                const double within = source_along(dy - dt, dest_mid_h, src_mid_h, tile_y[dx < dl ? 0 : dx >= dest_w - dr ? 2 : 1], c.repeat_y);
                if (within < 0) continue;
                sy = st + within;
            }

            // The centre piece is only painted when `fill` asked for it.
            const bool in_middle_x = dx >= dl && dx < dest_w - dr;
            const bool in_middle_y = dy >= dt && dy < dest_h - db;
            if (in_middle_x && in_middle_y && !c.slice.fill) continue;

            const double from_x = dx < dl ? 0 : in_middle_x ? sl : img.width - sr;
            const double from_y = dy < dt ? 0 : in_middle_y ? st : img.height - sb;
            const double to_x = dx < dl ? sl : in_middle_x ? img.width - sr : img.width;
            const double to_y = dy < dt ? st : in_middle_y ? img.height - sb : img.height;
            sample(img, sx, sy, from_x, to_x, from_y, to_y, out_rgba->data() + (static_cast<size_t>(ty) * tex_w + tx) * 4);
        }
    }
}

} // namespace weva
