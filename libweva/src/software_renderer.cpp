#include "weva/software_renderer.h"

#include "weva/background.h"

#include <algorithm>
#include <cmath>

namespace weva {

namespace {

// Twice the signed area of the triangle abp. Positive on one winding, negative
// on the other; the sign is what tells the rasterizer which way the triangle
// is wound.
double edge(const Vec2& a, const Vec2& b, double px, double py) {
    return (static_cast<double>(b.x) - a.x) * (py - a.y) -
           (static_cast<double>(b.y) - a.y) * (px - a.x);
}

// The fill rule: a pixel exactly on a shared edge must be claimed by exactly
// one of the two triangles, or the seam is drawn twice. Drawing it twice is
// visible whenever the colour is translucent — and the core's meshes share
// edges everywhere, since a fan and a ring are both built from them.
bool is_top_left(const Vec2& a, const Vec2& b) {
    if (a.y == b.y) return b.x < a.x;   // a top edge, in a y-down space
    return b.y < a.y;                   // a left edge
}

float srgb_from_linear(float c) {
    if (c <= 0.0f) return 0.0f;
    if (c >= 1.0f) return 1.0f;
    return c <= 0.0031308f ? c * 12.92f
                           : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

float linear_from_srgb(float c) {
    if (c <= 0.0f) return 0.0f;
    if (c >= 1.0f) return 1.0f;
    return c <= 0.04045f ? c / 12.92f
                         : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

// A colour ready for the framebuffer: the components encoded, the alpha left
// alone. Straight alpha is a coverage fraction, not a light intensity, so
// gamma has nothing to say about it — which is also what Chrome does.
LinearColor encoded(const LinearColor& c) {
    return LinearColor(srgb_from_linear(c.r), srgb_from_linear(c.g), srgb_from_linear(c.b), c.a);
}

// The framebuffer keeps its components multiplied by alpha; these two put a
// straight-alpha colour in and take one back out.
LinearColor premultiply(const LinearColor& c) {
    return LinearColor(c.r * c.a, c.g * c.a, c.b * c.a, c.a);
}

LinearColor unpremultiply(const LinearColor& c) {
    if (c.a <= 0.0f) return LinearColor::transparent();
    return LinearColor(c.r / c.a, c.g / c.a, c.b / c.a, c.a);
}

} // namespace

SoftwareRenderer::SoftwareRenderer(int width, int height)
    : width_(std::max(0, width)), height_(std::max(0, height)),
      pixels_(static_cast<size_t>(std::max(0, width) * std::max(0, height))) {}

void SoftwareRenderer::clear(const LinearColor& color) {
    std::fill(pixels_.begin(), pixels_.end(), premultiply(encoded(color)));
}

void SoftwareRenderer::begin_opacity_group(float opacity) {
    opacity_groups_.push_back({std::move(pixels_), std::clamp(opacity, 0.0f, 1.0f)});
    pixels_.assign(static_cast<size_t>(width_) * height_, LinearColor::transparent());
}

void SoftwareRenderer::end_opacity_group() {
    if (opacity_groups_.empty()) return;
    auto group = std::move(opacity_groups_.back());
    opacity_groups_.pop_back();
    for (size_t i = 0; i < pixels_.size(); ++i) {
        const auto& src = pixels_[i];
        auto& dst = group.parent[i];
        const float inverse = 1.0f - src.a * group.opacity;
        dst = LinearColor(src.r * group.opacity + dst.r * inverse,
                          src.g * group.opacity + dst.g * inverse,
                          src.b * group.opacity + dst.b * inverse,
                          src.a * group.opacity + dst.a * inverse);
    }
    pixels_ = std::move(group.parent);
}

LinearColor SoftwareRenderer::pixel(int x, int y) const {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return LinearColor::transparent();
    const LinearColor c = unpremultiply(pixels_[static_cast<size_t>(y) * width_ + x]);
    // The buffer is sRGB-encoded; the interface promises linear, so decode.
    return LinearColor(linear_from_srgb(c.r), linear_from_srgb(c.g), linear_from_srgb(c.b), c.a);
}

std::vector<uint8_t> SoftwareRenderer::to_srgb_rgba() const {
    std::vector<uint8_t> out(pixels_.size() * 4);
    for (size_t i = 0; i < pixels_.size(); ++i) {
        // Straight alpha on the way out, which is what an RGBA image means and
        // what a caller compositing it over a page expects.
        const LinearColor c = unpremultiply(pixels_[i]);
        const auto b = [](float v) {
            return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
        };
        // Already encoded — see the note on pixels_ — so this only quantises.
        out[i * 4 + 0] = b(c.r);
        out[i * 4 + 1] = b(c.g);
        out[i * 4 + 2] = b(c.b);
        out[i * 4 + 3] = b(c.a);
    }
    return out;
}

GeometryHandle SoftwareRenderer::compile_geometry(const std::vector<Vertex>& vertices,
                                                  const std::vector<uint32_t>& indices) {
    const GeometryHandle h{next_id_++};
    geometry_[h.id] = Geometry{vertices, indices};
    return h;
}

void SoftwareRenderer::release_geometry(GeometryHandle g) { geometry_.erase(g.id); }

TextureHandle SoftwareRenderer::load_texture(std::string_view, Vec2i* out_size) {
    // No image decoding here: a null handle means the draw falls back to its
    // vertex colours, so an unsupported image degrades to a flat fill rather
    // than to nothing.
    if (out_size) *out_size = {0, 0};
    return {};
}

TextureHandle SoftwareRenderer::generate_texture(const std::vector<uint8_t>& rgba, Vec2i size) {
    if (size.x <= 0 || size.y <= 0) return {};
    if (rgba.size() < static_cast<size_t>(size.x) * size.y * 4) return {};
    const TextureHandle h{next_id_++};
    textures_[h.id] = Texture{rgba, size};
    return h;
}

void SoftwareRenderer::release_texture(TextureHandle t) { textures_.erase(t.id); }

void SoftwareRenderer::set_scissor(const Recti* rect) {
    if (rect) scissor_ = *rect;
    else scissor_.reset();
}

void SoftwareRenderer::set_transform(const Transform2D* transform) {
    transform_ = transform ? *transform : Transform2D::identity();
}

void SoftwareRenderer::blend(int x, int y, const LinearColor& color) {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return;
    if (scissor_) {
        if (x < scissor_->x || y < scissor_->y || x >= scissor_->x + scissor_->width ||
            y >= scissor_->y + scissor_->height) {
            return;
        }
    }
    if (coverage_) {
        // Coverage pass: the same walk, the same fill rule and the same
        // scissor, recording WHERE the shape lands instead of painting it.
        //
        // Geometric, not the vertex alpha — the shape of a backdrop-filter is
        // a region rather than a colour, and it is emitted transparent so that
        // a host which does not recognise the draw kind renders nothing
        // instead of a filled rectangle.
        if (x < coverage_rect_.x || y < coverage_rect_.y ||
            x >= coverage_rect_.x + coverage_rect_.width ||
            y >= coverage_rect_.y + coverage_rect_.height) {
            return;
        }
        (*coverage_)[static_cast<size_t>(y - coverage_rect_.y) * coverage_rect_.width +
                     (x - coverage_rect_.x)] = 1.0f;
        return;
    }
    LinearColor& dst = pixels_[static_cast<size_t>(y) * width_ + x];
    LinearColor src = color;
    if (blend_mode_ != BlendMode::Normal && dst.a > 0) {
        // CSS Compositing 1 §5.1: mixed with the backdrop where there is one.
        const float below[3] = {dst.r / dst.a, dst.g / dst.a, dst.b / dst.a}, own[3] = {src.r, src.g, src.b};
        float mixed[3];
        blend_colors(blend_mode_, below, own, mixed);
        src.r += dst.a * (mixed[0] - src.r);
        src.g += dst.a * (mixed[1] - src.g);
        src.b += dst.a * (mixed[2] - src.b);
    }
    // Source-over onto a PREMULTIPLIED destination, in the ENCODED space —
    // `src` arrives encoded and straight-alpha from raster_triangle, and
    // multiplying it by its own alpha here is what premultiplies it. See the
    // note on pixels_.
    const float inv = 1.0f - src.a;
    dst.r = src.r * src.a + dst.r * inv;
    dst.g = src.g * src.a + dst.g * inv;
    dst.b = src.b * src.a + dst.b * inv;
    dst.a = src.a + dst.a * inv;
}

void SoftwareRenderer::raster_triangle(const Vertex& v0, const Vertex& v1, const Vertex& v2,
                                       const Texture* tex) {
    const Vec2 a = v0.position, b = v1.position, c = v2.position;
    const double area = edge(a, b, c.x, c.y);
    if (area == 0) return;   // degenerate

    // Normalise to one winding so the fill rule below has a fixed sign to test
    // against. The core emits both, and flipping the vertex order is cheaper
    // than carrying the sign through every comparison.
    const Vertex& p0 = v0;
    const Vertex& p1 = area < 0 ? v2 : v1;
    const Vertex& p2 = area < 0 ? v1 : v2;
    const Vec2 q0 = p0.position, q1 = p1.position, q2 = p2.position;
    const double dbl_area = edge(q0, q1, q2.x, q2.y);

    int min_x = static_cast<int>(std::floor(std::min({q0.x, q1.x, q2.x})));
    int max_x = static_cast<int>(std::ceil(std::max({q0.x, q1.x, q2.x})));
    int min_y = static_cast<int>(std::floor(std::min({q0.y, q1.y, q2.y})));
    int max_y = static_cast<int>(std::ceil(std::max({q0.y, q1.y, q2.y})));
    min_x = std::max(min_x, 0);
    min_y = std::max(min_y, 0);
    max_x = std::min(max_x, width_ - 1);
    max_y = std::min(max_y, height_ - 1);

    const bool tl0 = is_top_left(q1, q2);
    const bool tl1 = is_top_left(q2, q0);
    const bool tl2 = is_top_left(q0, q1);

    // Encode the three corners ONCE, then interpolate between the encoded
    // values — which is where a gradient's midpoint is decided, so it has to
    // happen in the same space the blend does.
    const LinearColor c0 = encoded(p0.color), c1 = encoded(p1.color), c2 = encoded(p2.color);

    for (int y = min_y; y <= max_y; ++y) {
        for (int x = min_x; x <= max_x; ++x) {
            // Sampled at the pixel CENTRE, which is what makes a rect from
            // (0,0) to (10,10) cover exactly ten pixels per side.
            const double px = x + 0.5, py = y + 0.5;
            const double w0 = edge(q1, q2, px, py);
            const double w1 = edge(q2, q0, px, py);
            const double w2 = edge(q0, q1, px, py);
            const auto inside = [](double w, bool top_left) {
                return w > 0 || (w == 0 && top_left);
            };
            if (!inside(w0, tl0) || !inside(w1, tl1) || !inside(w2, tl2)) continue;

            const double l0 = w0 / dbl_area, l1 = w1 / dbl_area, l2 = w2 / dbl_area;
            LinearColor col;
            col.r = static_cast<float>(l0 * c0.r + l1 * c1.r + l2 * c2.r);
            col.g = static_cast<float>(l0 * c0.g + l1 * c1.g + l2 * c2.g);
            col.b = static_cast<float>(l0 * c0.b + l1 * c1.b + l2 * c2.b);
            col.a = static_cast<float>(l0 * c0.a + l1 * c1.a + l2 * c2.a);

            if (tex) {
                const double u = l0 * p0.tex_coord.x + l1 * p1.tex_coord.x + l2 * p2.tex_coord.x;
                const double v = l0 * p0.tex_coord.y + l1 * p1.tex_coord.y + l2 * p2.tex_coord.y;
                const int tx = std::clamp(static_cast<int>(u * tex->size.x), 0, tex->size.x - 1);
                const int ty = std::clamp(static_cast<int>(v * tex->size.y), 0, tex->size.y - 1);
                const size_t o = (static_cast<size_t>(ty) * tex->size.x + tx) * 4;
                // The texture modulates the vertex colour, which is what lets
                // one path serve both a glyph mask and a tinted image. The
                // texel bytes ARE sRGB, and `col` is now encoded too, so they
                // multiply directly — decoding the texel first would modulate
                // in a different space from the one the result is blended in.
                col.r *= tex->rgba[o + 0] / 255.0f;
                col.g *= tex->rgba[o + 1] / 255.0f;
                col.b *= tex->rgba[o + 2] / 255.0f;
                col.a *= tex->rgba[o + 3] / 255.0f;
            }
            blend(x, y, col);
        }
    }
}

void SoftwareRenderer::filter_backdrop(const std::vector<Vertex>& vertices,
                                       const std::vector<uint32_t>& indices,
                                       const BackdropEffect& effect) {
    if (vertices.empty() || indices.size() < 3) return;
    if (effect.blur_radius <= 0 && effect.color.is_identity()) return;

    // The shape's device bounds, clamped to the target and to any scissor.
    double lo_x = vertices[0].position.x, hi_x = lo_x;
    double lo_y = vertices[0].position.y, hi_y = lo_y;
    for (const Vertex& v : vertices) {
        lo_x = std::min<double>(lo_x, v.position.x);
        hi_x = std::max<double>(hi_x, v.position.x);
        lo_y = std::min<double>(lo_y, v.position.y);
        hi_y = std::max<double>(hi_y, v.position.y);
    }
    int x0 = std::max(0, static_cast<int>(std::floor(lo_x)));
    int y0 = std::max(0, static_cast<int>(std::floor(lo_y)));
    int x1 = std::min(width_, static_cast<int>(std::ceil(hi_x)));
    int y1 = std::min(height_, static_cast<int>(std::ceil(hi_y)));
    if (scissor_) {
        x0 = std::max(x0, scissor_->x);
        y0 = std::max(y0, scissor_->y);
        x1 = std::min(x1, scissor_->x + scissor_->width);
        y1 = std::min(y1, scissor_->y + scissor_->height);
    }
    if (x1 <= x0 || y1 <= y0) return;

    const Recti shape{x0, y0, x1 - x0, y1 - y0};
    std::vector<float> coverage(static_cast<size_t>(shape.width) * shape.height, 0.0f);

    // Rasterize the shape into the mask through the ordinary triangle walk, so
    // the corners it stays inside are the ones a fill would have produced.
    coverage_ = &coverage;
    coverage_rect_ = shape;
    for (size_t i = 0; i + 2 < indices.size(); i += 3) {
        if (indices[i] >= vertices.size() || indices[i + 1] >= vertices.size() ||
            indices[i + 2] >= vertices.size()) {
            continue;
        }
        raster_triangle(vertices[indices[i]], vertices[indices[i + 1]], vertices[indices[i + 2]],
                        nullptr);
    }
    coverage_ = nullptr;

    // A blur reaches beyond the shape, and the source for the pixels near its
    // edge is OUTSIDE it. Read a padded region so the edge is not blurred
    // against nothing, which would darken it into a halo.
    const double sigma = effect.blur_radius / 2.0;
    const int pad = effect.blur_radius > 0
                        ? std::max(1, static_cast<int>(std::ceil(sigma * 3.0)))
                        : 0;
    const int rx0 = std::max(0, shape.x - pad);
    const int ry0 = std::max(0, shape.y - pad);
    const int rx1 = std::min(width_, shape.x + shape.width + pad);
    const int ry1 = std::min(height_, shape.y + shape.height + pad);
    const int rw = rx1 - rx0, rh = ry1 - ry0;
    if (rw <= 0 || rh <= 0) return;

    // The buffer is already sRGB-encoded and premultiplied, which is exactly
    // what blur_rgba wants back after it un-premultiplies — and it is the space
    // `filter: blur()` blurs in, so the two agree by construction.
    std::vector<uint8_t> rgba(static_cast<size_t>(rw) * rh * 4);
    const auto to_byte = [](float v) {
        return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
    };
    for (int y = 0; y < rh; ++y) {
        for (int x = 0; x < rw; ++x) {
            const auto& source = effect.source_parent && !opacity_groups_.empty()
                ? opacity_groups_.back().parent : pixels_;
            const LinearColor c = unpremultiply(source[static_cast<size_t>(y + ry0) * width_ + (x + rx0)]);
            uint8_t* p = rgba.data() + (static_cast<size_t>(y) * rw + x) * 4;
            p[0] = to_byte(c.r);
            p[1] = to_byte(c.g);
            p[2] = to_byte(c.b);
            p[3] = to_byte(c.a);
        }
    }
    if (effect.blur_radius > 0) blur_rgba(&rgba, rw, rh, sigma);

    // Then the colour transform, in sRGB, on the blurred result — the order
    // `backdrop-filter: blur(26px) saturate(1.7)` asks for.
    for (int y = shape.y; y < shape.y + shape.height; ++y) {
        for (int x = shape.x; x < shape.x + shape.width; ++x) {
            const float cov = coverage[static_cast<size_t>(y - shape.y) * shape.width + (x - shape.x)];
            if (cov <= 0) continue;
            const uint8_t* p = rgba.data() + (static_cast<size_t>(y - ry0) * rw + (x - rx0)) * 4;
            float in[3] = {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f};
            float out[3];
            for (int i = 0; i < 3; ++i) {
                out[i] = effect.color.m[i][0] * in[0] + effect.color.m[i][1] * in[1] +
                         effect.color.m[i][2] * in[2] + effect.color.add[i];
                out[i] = std::clamp(out[i], 0.0f, 1.0f);
            }
            const float a = std::clamp(p[3] / 255.0f * effect.color.alpha, 0.0f, 1.0f);
            // Composite the filtered image source-over, retaining the original
            // backdrop at partial element/filter opacity and clipped edges.
            LinearColor& dst = pixels_[static_cast<size_t>(y) * width_ + x];
            const LinearColor filtered(out[0] * a, out[1] * a, out[2] * a, a);
            dst.r += (filtered.r - dst.r * a) * cov;
            dst.g += (filtered.g - dst.g * a) * cov;
            dst.b += (filtered.b - dst.b * a) * cov;
            dst.a += (filtered.a - dst.a * a) * cov;
        }
    }
}

void SoftwareRenderer::render_geometry(GeometryHandle g, Vec2 translation, TextureHandle t) {
    auto git = geometry_.find(g.id);
    if (git == geometry_.end()) return;
    const Geometry& geo = git->second;
    auto tit = textures_.find(t.id);
    const Texture* tex = tit == textures_.end() ? nullptr : &tit->second;

    for (size_t i = 0; i + 2 < geo.indices.size(); i += 3) {
        Vertex v[3];
        bool ok = true;
        for (int k = 0; k < 3; ++k) {
            const uint32_t idx = geo.indices[i + k];
            if (idx >= geo.vertices.size()) { ok = false; break; }
            v[k] = geo.vertices[idx];
            double tx = 0, ty = 0;
            transform_.apply(v[k].position.x + translation.x, v[k].position.y + translation.y,
                             &tx, &ty);
            v[k].position = {static_cast<float>(tx), static_cast<float>(ty)};
        }
        // An out-of-range index skips its triangle rather than reading past the
        // buffer: a backend must not fault on malformed geometry.
        if (ok) raster_triangle(v[0], v[1], v[2], tex);
    }
}

} // namespace weva
