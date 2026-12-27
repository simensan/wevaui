#include "weva/paint.h"
#include "parallel.h"
#include "weva/css_number.h"
#include "weva/grapheme.h"
#include "weva/form_values.h"
#include "weva/form_state.h"
#include "weva/range_track.h"
#include "weva/box_builder.h"

#include "weva/background.h"
#include "weva/border_image.h"
#include "weva/block_layout.h"
#include "weva/css_value.h"
#include "weva/css_token.h"
#include "weva/positioning.h"
#include "weva/scrollbar.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <functional>
#include <limits>
#include <forward_list>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include <unordered_map>

namespace weva {

TextureHandle TextureCache::get(const std::string& key) {
    auto it = entries_.find(key);
    if (it == entries_.end()) {
        ++misses_;
        return {};
    }
    it->second.used = true;
    ++hits_;
    return it->second.texture;
}

void TextureCache::put(const std::string& key, TextureHandle texture) {
    const auto old = entries_.find(key);
    if (old != entries_.end()) by_texture_.erase(old->second.texture.id);
    entries_[key] = Entry{texture, true};
    by_texture_[texture.id] = &entries_[key];
}

void TextureCache::retain(TextureHandle texture) {
    const auto it = by_texture_.find(texture.id);
    if (it != by_texture_.end()) it->second->used = true;
}

void TextureCache::begin_pass() {
    hits_ = 0;
    misses_ = 0;
    for (auto& kv : entries_) kv.second.used = false;
}

void TextureCache::end_pass(RenderInterface* backend) {
    static const bool cache_log = std::getenv("WEVA_CACHE_LOG") != nullptr;
    if (cache_log)
        std::fprintf(stderr, "[cache] hits %d misses %d entries %zu\n", hits_, misses_,
                     entries_.size());

    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->second.used) {
            ++it;
            continue;
        }
        if (backend) backend->release_texture(it->second.texture);
        by_texture_.erase(it->second.texture.id);
        it = entries_.erase(it);
    }
}

void TextureCache::release_all(RenderInterface* backend) {
    if (backend) {
        for (auto& kv : entries_) backend->release_texture(kv.second.texture);
    }
    entries_.clear();
    by_texture_.clear();
}

namespace {

class SharedRasterCache {
public:
    std::shared_ptr<const SharedPixels> find(const std::string& key) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(key);
        if (it == entries_.end()) return nullptr;
        order_.splice(order_.begin(), order_, it->second.position);
        return it->second.pixels;
    }
    void insert(const std::string& key, std::shared_ptr<const SharedPixels> pixels) {
        if (!pixels) return;
        const size_t size = cost(key, *pixels);
        std::lock_guard<std::mutex> lock(mutex_);
        // One entry larger than the whole budget would only evict everything.
        if (size > limit_) return;
        const auto old = entries_.find(key);
        if (old != entries_.end()) {
            bytes_ -= cost(key, *old->second.pixels);
            order_.erase(old->second.position);
            entries_.erase(old);
        }
        order_.push_front(key);
        entries_[key] = Entry{std::move(pixels), order_.begin()};
        bytes_ += size;
        trim();
    }
    void set_limit(size_t bytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        limit_ = bytes;
        trim();
    }
    size_t bytes() {
        std::lock_guard<std::mutex> lock(mutex_);
        return bytes_;
    }

private:
    struct Entry {
        std::shared_ptr<const SharedPixels> pixels;
        std::list<std::string>::iterator position;
    };
    static size_t cost(const std::string& key, const SharedPixels& p) {
        return p.rgba.size() + key.size() + sizeof(Entry);
    }
    void trim() {
        while (bytes_ > limit_ && !order_.empty()) {
            const auto it = entries_.find(order_.back());
            bytes_ -= cost(it->first, *it->second.pixels);
            entries_.erase(it);
            order_.pop_back();
        }
    }
    std::mutex mutex_;
    size_t limit_ = kDefaultSharedRasterBytes;
    size_t bytes_ = 0;
    std::list<std::string> order_;   // most recently used first
    std::unordered_map<std::string, Entry> entries_;
};

SharedRasterCache& shared_raster_cache() {
    static SharedRasterCache cache;
    return cache;
}

} // namespace

std::shared_ptr<const SharedPixels> shared_raster_find(const std::string& key) {
    return shared_raster_cache().find(key);
}
void shared_raster_insert(const std::string& key, std::shared_ptr<const SharedPixels> pixels) {
    shared_raster_cache().insert(key, std::move(pixels));
}
void set_shared_raster_limit(size_t bytes) { shared_raster_cache().set_limit(bytes); }
size_t shared_raster_bytes() { return shared_raster_cache().bytes(); }

// A clip in force for a subtree: `clip-path`, or the rounded padding box of an
// `overflow: hidden` box. Chained through the parent so nested clips all
// apply; shared by the PaintState copies below rather than copied per box.
// Polygons are in SCREEN coordinates — mapped through the transform in force
// where the clip was pushed — because a descendant may add a transform of
// its own: a road rotated across a round map is clipped where it lands, not
// where it was laid out.
struct ClipNode {
    BoxId overflow_owner = kNoBox; // clip-path is never escaped by positioning.
    const Element* overflow_element = nullptr;
    std::vector<ClipPoint> polygon;
    std::shared_ptr<const ClipNode> parent;
    // The polygon triangulated, bounded, and with its inscribed rectangle
    // found -- all of which depend on the polygon alone, so a rounded scroller
    // works them out once rather than once per box inside it.
    //
    // LAZILY, though, and that is not a detail. contains_box already turns
    // most draws away before any of this is needed, so preparing eagerly in
    // push_clip made layout-stress SLOWER -- 13.7 ms to 14.9 -- by paying for
    // work the common path never asks for. Measured both ways.
    mutable PreparedClip prepared;
    mutable bool prepared_ready = false;

    const PreparedClip& clip_shape() const {
        if (!prepared_ready) {
            prepared.polygon = polygon;
            prepared.prepare();
            prepared_ready = true;
        }
        return prepared;
    }

    // Bounds and winding, so a mesh that plainly needs no clipping can skip it.
    // A rounded `overflow: hidden` clips every descendant draw, and a blurred
    // box shadow inside one is up to 48 nested rings each cut against a
    // hundred-vertex polygon -- 90us a ring, and 10 ms of match3-endgame's
    // 15 ms update.
    double min_x = 0, min_y = 0, max_x = 0, max_y = 0;
    double orient = 1;   // sign of the signed area: which side of an edge is in

    void prepare() {
        min_x = min_y = 1e300;
        max_x = max_y = -1e300;
        double area2 = 0;
        for (size_t i = 0; i < polygon.size(); ++i) {
            const ClipPoint& a = polygon[i];
            const ClipPoint& b = polygon[(i + 1) % polygon.size()];
            min_x = std::min(min_x, a.x);
            min_y = std::min(min_y, a.y);
            max_x = std::max(max_x, a.x);
            max_y = std::max(max_y, a.y);
            area2 += a.x * b.y - b.x * a.y;
        }
        orient = area2 >= 0 ? 1.0 : -1.0;
    }

    bool intersects_box(double x0, double y0, double x1, double y1) const {
        return !(x1 < min_x || x0 > max_x || y1 < min_y || y0 > max_y);
    }

    // True when the whole box lies inside every edge's inward half-plane. That
    // region is the polygon's kernel, which is contained in the polygon for any
    // simple polygon -- so a true answer is sound, and a false one only means
    // the clip runs as before.
    //
    // The inscribed rectangle prepare() found would answer this in O(1) rather
    // than O(edges). Measured, and it is not worth it: the rectangle is the
    // more conservative test, so more meshes fall through to the per-triangle
    // path, and layout-stress came out very slightly SLOWER.
    bool contains_box(double x0, double y0, double x1, double y1) const {
        if (x0 < min_x || x1 > max_x || y0 < min_y || y1 > max_y) return false;
        const double cx[4] = {x0, x1, x1, x0};
        const double cy[4] = {y0, y0, y1, y1};
        for (size_t i = 0; i < polygon.size(); ++i) {
            const ClipPoint& a = polygon[i];
            const ClipPoint& b = polygon[(i + 1) % polygon.size()];
            const double dx = b.x - a.x, dy = b.y - a.y;
            for (int c = 0; c < 4; ++c) {
                if ((dx * (cy[c] - a.y) - dy * (cx[c] - a.x)) * orient < 0) return false;
            }
        }
        return true;
    }
};

// The colour half of `filter` (Filter Effects L1 §8): brightness, contrast,
// grayscale, sepia, saturate, invert and opacity compose into one affine
// colour transform, applied in sRGB to every vertex colour and generated
// texel painted under the box. Nested filters compose parent-after-child.
// blur() and drop-shadow() are handled separately (a padded rasterize; an
// outer shadow); url() filters are not applied.
struct ColorFilter {
    float m[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    float add[3] = {0, 0, 0};
    float alpha = 1;

    // this = other ∘ this (apply this first, then other).
    void then(const ColorFilter& o) {
        float nm[3][3];
        float na[3];
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                nm[r][c] = o.m[r][0] * m[0][c] + o.m[r][1] * m[1][c] + o.m[r][2] * m[2][c];
            }
            na[r] = o.m[r][0] * add[0] + o.m[r][1] * add[1] + o.m[r][2] * add[2] + o.add[r];
        }
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) m[r][c] = nm[r][c];
            add[r] = na[r];
        }
        alpha *= o.alpha;
    }
    void apply_srgb(float* r, float* g, float* b, float* a) const {
        const float in[3] = {*r, *g, *b};
        float out[3];
        for (int i = 0; i < 3; ++i) {
            out[i] = m[i][0] * in[0] + m[i][1] * in[1] + m[i][2] * in[2] + add[i];
            out[i] = std::min(1.f, std::max(0.f, out[i]));
        }
        *r = out[0];
        *g = out[1];
        *b = out[2];
        *a *= alpha;
    }
};

struct OverflowClip {
    BoxId owner;
    Recti rect;
    double scroll_x, scroll_y;
    std::shared_ptr<const OverflowClip> parent;
    const Element* owner_element = nullptr;
};

LinearColor resolve_color(const ComputedStyle* style, std::string_view property);

bool PaintReplayInputs::operator==(const PaintReplayInputs& o) const {
    const auto same_owner = [](BoxId a, const Element* ae, BoxId b, const Element* be) {
        return ae || be ? ae && ae == be : a == b;
    };
    if (x != o.x || y != o.y || opacity != o.opacity ||
        !same_owner(canvas_owner, canvas_element, o.canvas_owner, o.canvas_element) ||
        transformed != o.transformed || (transformed && xform != o.xform) ||
        scissor.has_value() != o.scissor.has_value() ||
        !same_owner(absolute_cb, absolute_cb_element, o.absolute_cb, o.absolute_cb_element) ||
        !same_owner(fixed_cb, fixed_cb_element, o.fixed_cb, o.fixed_cb_element) ||
        text_clip_element != o.text_clip_element || text_clip_version != o.text_clip_version ||
        text_clip_area.x != o.text_clip_area.x ||
        text_clip_area.y != o.text_clip_area.y || text_clip_area.width != o.text_clip_area.width ||
        text_clip_area.height != o.text_clip_area.height || blend != o.blend) return false;
    if (scissor && (scissor->x != o.scissor->x || scissor->y != o.scissor->y ||
                    scissor->width != o.scissor->width || scissor->height != o.scissor->height)) return false;
    const DecoratingBlock *da = decorated_by.get(), *db = o.decorated_by.get();
    for (; da && db; da = da->parent.get(), db = db->parent.get())
        if (da->style != db->style || da->version != db->version) return false;
    if (da || db) return false;
    const ClipNode* a = clip.get();
    const ClipNode* b = o.clip.get();
    while (a && b) {
        if (a == b) break;
        if (!same_owner(a->overflow_owner, a->overflow_element, b->overflow_owner, b->overflow_element) ||
            a->polygon.size() != b->polygon.size()) return false;
        for (size_t i = 0; i < a->polygon.size(); ++i)
            if (a->polygon[i].x != b->polygon[i].x || a->polygon[i].y != b->polygon[i].y) return false;
        a = a->parent.get();
        b = b->parent.get();
    }
    if (bool(a) != bool(b) || bool(filter) != bool(o.filter)) return false;
    const auto* oa = overflow.get();
    const auto* ob = o.overflow.get();
    while (oa && ob) {
        if (oa == ob) break;
        if (!same_owner(oa->owner, oa->owner_element, ob->owner, ob->owner_element) ||
            oa->rect.x != ob->rect.x || oa->rect.y != ob->rect.y ||
            oa->rect.width != ob->rect.width || oa->rect.height != ob->rect.height ||
            oa->scroll_x != ob->scroll_x || oa->scroll_y != ob->scroll_y) return false;
        oa = oa->parent.get(); ob = ob->parent.get();
    }
    if (bool(oa) != bool(ob)) return false;
    if (filter && filter != o.filter) {
        if (filter->alpha != o.filter->alpha) return false;
        for (int r = 0; r < 3; ++r) {
            if (filter->add[r] != o.filter->add[r]) return false;
            for (int c = 0; c < 3; ++c)
                if (filter->m[r][c] != o.filter->m[r][c]) return false;
        }
    }
    return true;
}

namespace {

std::string_view get(const ComputedStyle* s, std::string_view property) {
    return s ? s->get(property) : std::string_view();
}
std::string_view get(const ComputedStyle* s, PropertyName property) {
    return s ? s->get(property) : std::string_view();
}

double radius_component(const CssValue* value, const LayoutContext& ctx, double font_size,
                        double basis) {
    const ResolvedLength r = resolve_length_value(value, ctx, font_size, basis);
    if (r.kind == LengthKind::Length) return std::max(0.0, r.pixels);
    if (r.kind == LengthKind::Percent) return std::max(0.0, basis * r.percent * 0.01);
    return 0;
}

// A corner radius may be one value (circular) or two (elliptical), and the two
// axes resolve against different basis lengths.
CornerRadius corner(const ComputedStyle* style, int property,
                    const LayoutContext& ctx, double font_size, double width, double height) {
    const std::string_view raw = style->get(property);
    // Do not populate a parse-cache slot for the overwhelmingly common zero.
    if (raw.empty() || raw == "0" || raw == "0px") return {};
    const CssValue* x = style->parsed(property);
    const CssValue* y = x;
    if (x && x->kind() == CssValueKind::List) {
        const auto& list = static_cast<const CssValueList&>(*x);
        if (list.separator != CssListSeparator::Space || list.items.size() != 2) return {};
        x = list.items[0].get();
        y = list.items[1].get();
    }
    // Cache syntax only. The same style can paint boxes of different sizes,
    // and percentages, font units and calc() must consume their current inputs.
    return CornerRadius(radius_component(x, ctx, font_size, width),
                        radius_component(y, ctx, font_size, height));
}

// `letter-spacing` in px: a length, or a percentage of the font size (the
// reading inline layout takes, css-text-4).
double letter_spacing_of(const ComputedStyle* style, const LayoutContext& ctx, double font_size) {
    const std::string_view raw = get(style, WEVA_PROP("letter-spacing"));
    if (raw.empty() || raw == "normal") return 0;
    const ResolvedLength r = resolve_length(style, "letter-spacing", ctx, font_size, std::nullopt);
    if (r.kind == LengthKind::Length) return r.pixels;
    if (r.kind == LengthKind::Percent) return font_size * r.percent * 0.01;
    return 0;
}

std::vector<std::string_view> split_shadow_list(std::string_view s, char sep);

// Color filters are evaluated on vertex colors; element opacity is owned by
// the isolated group around its subtree.
float srgb_to_linear_f(float v);
float linear_to_srgb_f(float v) {
    if (v <= 0) return 0;
    if (v >= 1) return 1;
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.f / 2.4f) - 0.055f;
}

LinearColor filter_color(const LinearColor& c, const ColorFilter& f) {
    float r = linear_to_srgb_f(c.r), g = linear_to_srgb_f(c.g), b = linear_to_srgb_f(c.b), a = c.a;
    f.apply_srgb(&r, &g, &b, &a);
    return LinearColor(srgb_to_linear_f(r), srgb_to_linear_f(g), srgb_to_linear_f(b), a);
}

void filter_vertices(std::vector<Vertex>* vertices, const ColorFilter& f) {
    for (Vertex& v : *vertices) v.color = filter_color(v.color, f);
}

// Straight-alpha sRGB8 texels, in place (generated backgrounds).
void filter_rgba(std::vector<uint8_t>* rgba, const ColorFilter& f) {
    for (size_t i = 0; i + 3 < rgba->size(); i += 4) {
        float r = (*rgba)[i] / 255.f, g = (*rgba)[i + 1] / 255.f, b = (*rgba)[i + 2] / 255.f,
              a = (*rgba)[i + 3] / 255.f;
        f.apply_srgb(&r, &g, &b, &a);
        (*rgba)[i] = static_cast<uint8_t>(std::lround(r * 255));
        (*rgba)[i + 1] = static_cast<uint8_t>(std::lround(g * 255));
        (*rgba)[i + 2] = static_cast<uint8_t>(std::lround(b * 255));
        (*rgba)[i + 3] = static_cast<uint8_t>(std::lround(a * 255));
    }
}

// WEVA_PAINT_LOG attributes a paint pass to its parts. Paint stayed the whole
// cost of an update after the texture cache landed, and a per-pass total does
// not say which part -- shadows, text or the backend -- to look at.
struct PaintProfile {
    double shadows = 0, text = 0, backgrounds = 0, other = 0;
    double shadow_tess = 0, shadow_draw = 0;
    int shadow_layers = 0;
    // The blurred-shadow texture, broken into its four steps. Charging the
    // whole of paint_blurred_box_shadow to `shadows` said glass spent 5 ms
    // there and nothing about which part, and reasoning about which part
    // guessed wrong twice.
    double shadow_raster = 0, shadow_blur = 0, shadow_punch = 0, shadow_upload = 0;
    int shadow_textures = 0;
    // Disjoint from backgrounds/shadows/text: filter:blur takes its own
    // background raster path. Its sub-scopes nest here, never in `rest`.
    double filters = 0, filter_raster = 0, filter_blur = 0, filter_upload = 0;
    int filter_textures = 0;
    // draw_mesh, the one path every draw goes through. Reported as "of which"
    // rather than subtracted from `rest`, because it NESTS inside the other
    // buckets -- a text draw is inside `text` AND inside this. Subtracting a
    // nested bucket would make the remainder a lie.
    double submit = 0;
    // Nested attribution, like submit: plain fills/borders do not run through
    // the layered-background scope, and color parsing occurs in many buckets.
    double decoration_build = 0, decoration_draw = 0, colors = 0;
    int shared_hits = 0;   // textures another document had rasterized
    long submit_calls = 0;
    long submit_clipped = 0;
    int glyph_subtrees_reused = 0;
    bool on = false;
};
// Thread-local: two documents can paint at once, and a diagnostic must not
// introduce a data race to collect its numbers.
thread_local PaintProfile g_paint_profile;

struct ProfileScope {
    double* slot;
    std::chrono::steady_clock::time_point t0;
    explicit ProfileScope(double* s)
        : slot(g_paint_profile.on ? s : nullptr) {
        if (slot) t0 = std::chrono::steady_clock::now();
    }
    ~ProfileScope() { close(); }
    // Ends the measurement early, for a region that finishes before its
    // enclosing block does.
    void close() {
        if (!slot) return;
        *slot += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                     .count();
        slot = nullptr;
    }
};

} // namespace

// Textures a pass needs, rasterized together once the tree has been walked.
//
// Opening a screen is almost all rasterizing: hud spends 56 of its 63 ms
// there, across 23 gradient, shadow and blur textures made one after another
// in tree order. Rows of one large texture already split across
// threads, but most textures are too small to split, and glass's 23 shadow
// textures ran serially on one core. Paint now takes a texture's id when it
// draws the quad and leaves the pixels to a job; the jobs run side by side
// at the end of paint_tree. Each job does exactly what the inline raster
// did, so the pixels are byte-identical.
struct RasterQueue {
    struct Job {
        TextureHandle texture;
        long long cost = 0;   // estimated nanoseconds; see raster_cost
        const char* kind = "";
        std::function<void(std::vector<uint8_t>*)> raster;
        // Non-empty when the pixels may serve other documents too.
        std::string shared_key;
        int width = 0, height = 0;
    };
    std::vector<Job> jobs;
};

namespace {

// What a job costs, in rough nanoseconds on a desktop core, to decide which
// jobs are worth all the threads and which share them. Calibrated with
// WEVA_RASTER_JOB_LOG across the sample corpus; only the ordering matters.
long long blur_cost(int w, int h, int channels) {
    return static_cast<long long>(w) * h * (channels > 1 ? 70 : 25);
}
long long coverage_cost(int w, int h) { return static_cast<long long>(w) * h * 8; }
long long upsample_cost(int w, int h) { return static_cast<long long>(w) * h * 6; }

// The texture `raster` fills, queued when the backend can take its pixels
// later and made now otherwise. `raster` must capture by value: a queued one
// runs after the caller has returned.
//
// `shared_key`, when not empty, names the pixels for every document: another
// document that already rasterized them hands them over, and pixels made here
// are kept for the next (SharedRasterCache).
template <typename Raster>
TextureHandle make_texture(const PaintContext& paint, int w, int h, const char* kind,
                           long long cost, const std::string& shared_key, Raster&& raster) {
    if (!shared_key.empty()) {
        const std::shared_ptr<const SharedPixels> hit = shared_raster_find(shared_key);
        if (hit && hit->width == w && hit->height == h) {
            ++g_paint_profile.shared_hits;
            return paint.backend->generate_texture(hit->rgba, {w, h});
        }
    }
    if (paint.raster_queue) {
        const TextureHandle t = paint.backend->reserve_texture({w, h});
        if (t) {
            paint.raster_queue->jobs.push_back(
                {t, cost, kind, std::forward<Raster>(raster), shared_key, w, h});
            return t;
        }
    }
    // WEVA_RASTER_JOB_LOG: a texture made here is not a job, and its time is
    // spent inside whichever paint scope asked for it, so it is named too.
    static const bool job_log = std::getenv("WEVA_RASTER_JOB_LOG") != nullptr;
    const auto t0 = job_log ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::vector<uint8_t> rgba;
    raster(&rgba);
    if (job_log) {
        std::fprintf(stderr, "  [raster inline] %-7s cost %10lld  %8.3f ms\n", kind, cost,
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    if (!shared_key.empty()) {
        shared_raster_insert(shared_key, std::make_shared<const SharedPixels>(SharedPixels{rgba, w, h}));
    }
    return paint.backend->generate_texture(rgba, {w, h});
}

// Whether a background's CSS resolves against anything its texture key does
// not hold. The key has the font size, the box and the viewport; a `ch` or
// `ex` is measured in the document's own fonts, which another document may not
// share. Deliberately blunt -- any digit followed by one of these letters
// counts -- since a false positive only means the texture is not shared.
bool uses_font_units(std::string_view css) {
    static constexpr std::string_view kUnits[] = {"ch", "ex", "ic", "cap", "lh", "rch", "rex",
                                                  "ric", "rcap", "rlh"};
    for (size_t i = 1; i < css.size(); ++i) {
        const char before = css[i - 1];
        if (!(before >= '0' && before <= '9') && before != '.') continue;
        const std::string_view rest = css.substr(i);
        for (const std::string_view unit : kUnits) {
            if (rest.substr(0, unit.size()) == unit) return true;
        }
    }
    return false;
}

// The document-independent form of a background texture key, or empty when
// the picture depends on the document: a font-relative unit, or an image
// layer with nothing to name its pixels by.
//
// A decoded image has such a name. Its resource_version is unique in the
// process (ImageStore::publish), so two documents that hold the same number
// hold the same pixels whatever their URLs and base paths say; it is what an
// <img> is already shared under (replaced_image_key). The caller appends the
// versions (append_image_versions) to what this returns. An image that has
// not decoded has no version yet, and one without a URL is not versioned by
// the caller, so neither is shared.
std::string shared_background_key(const char* kind, const std::string& key,
                                  const std::vector<BackgroundLayer>& layers,
                                  const LayoutContext& ctx) {
    for (const BackgroundLayer& l : layers) {
        if (l.url.empty() ? l.image != nullptr : !l.image || l.image->resource_version == 0) {
            return {};
        }
    }
    if (uses_font_units(key)) return {};
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s|%.3f;%.3f;%.3f;%.3f;%.3f|", kind, ctx.viewport_width_px,
                  ctx.viewport_height_px, ctx.root_font_size_px, ctx.root_line_height_px,
                  ctx.dpi_pixels_per_inch);
    return buf + key;
}

// Runs a pass's queued jobs and hands each its texture's pixels.
//
// A job larger than a thread's share of what remains runs alone, first,
// splitting its own rows as before; a viewport-sized background is one job and
// would otherwise leave three threads idle while it ran. The rest go to every
// thread at once, largest first, each on one thread (raster_job_worker). A
// pass with a few large textures therefore runs as it did; one with many
// small ones -- glass's 23 shadows -- runs them side by side.
void run_raster_jobs(RasterQueue* queue, RenderInterface* backend) {
    std::vector<RasterQueue::Job>& jobs = queue->jobs;
    if (jobs.empty()) return;
    std::vector<std::vector<uint8_t>> pixels(jobs.size());
    std::vector<size_t> order(jobs.size());
    long long total = 0;
    for (size_t i = 0; i < jobs.size(); ++i) {
        order[i] = i;
        total += jobs[i].cost;
    }
    std::stable_sort(order.begin(), order.end(),
                     [&](size_t a, size_t b) { return jobs[a].cost > jobs[b].cost; });
    const int threads = raster_thread_count();
    // Below about a millisecond of work in all, starting threads costs more.
    constexpr long long kParallelNanoseconds = 1000000;
    size_t next = 0;
    if (threads <= 1 || total < kParallelNanoseconds) {
        next = order.size();
    } else {
        // Against what is LEFT: once the largest are out of the way, a job
        // that was a small share of the whole can be most of the rest, and
        // on one thread it would finish long after the others.
        long long remaining = total;
        while (next < order.size() && jobs[order[next]].cost * threads >= remaining) {
            remaining -= jobs[order[next]].cost;
            ++next;
        }
    }
    // WEVA_RASTER_JOB_LOG: each job's estimate beside what it took, which is
    // what the estimates are calibrated against.
    static const bool job_log = std::getenv("WEVA_RASTER_JOB_LOG") != nullptr;
    std::vector<double> took(job_log ? jobs.size() : 0);
    const auto run = [&](size_t i) {
        const auto t0 = job_log ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        jobs[i].raster(&pixels[i]);
        if (job_log) {
            took[i] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        }
    };
    // The large ones, or everything when there is nothing to share.
    for (size_t k = 0; k < next; ++k) run(order[k]);
    if (next < order.size()) {
        std::atomic<size_t> cursor{next};
        const auto work = [&] {
            bool& worker = raster_job_worker();
            const bool was = worker;
            worker = true;
            for (size_t k; (k = cursor.fetch_add(1)) < order.size();) run(order[k]);
            worker = was;
        };
        const size_t remaining = order.size() - next;
        const int helpers = static_cast<int>(std::min<size_t>(static_cast<size_t>(threads), remaining)) - 1;
        std::vector<std::thread> pool;
        pool.reserve(static_cast<size_t>(std::max(0, helpers)));
        for (int t = 0; t < helpers; ++t) pool.emplace_back(work);
        work();
        for (std::thread& t : pool) t.join();
    }
    if (job_log) {
        for (size_t k = 0; k < order.size(); ++k) {
            const size_t i = order[k];
            std::fprintf(stderr, "  [raster job] %-7s cost %10lld  %8.3f ms%s\n", jobs[i].kind, jobs[i].cost,
                         took[i], k < next ? "  (alone)" : "");
        }
    }
    for (size_t i = 0; i < jobs.size(); ++i) {
        if (!jobs[i].shared_key.empty()) {
            shared_raster_insert(jobs[i].shared_key, std::make_shared<const SharedPixels>(
                                                         SharedPixels{pixels[i], jobs[i].width, jobs[i].height}));
        }
        backend->fill_texture(jobs[i].texture, std::move(pixels[i]));
    }
    jobs.clear();
}

// Consumes a temporary mesh. Callers must finish any geometry measurements
// before handing it over; retained draws own their buffers in the backend.
void draw_mesh(Mesh&& mesh, RenderInterface* backend, TextureHandle tex, double opacity = 1,
               const Transform2D* xform = nullptr, const ClipNode* clip = nullptr,
               const ColorFilter* filter = nullptr) {
    if (mesh.empty()) return;
    ProfileScope prof(&g_paint_profile.submit);
    if (g_paint_profile.on) {
        ++g_paint_profile.submit_calls;
        if (clip) ++g_paint_profile.submit_clipped;
    }
    // A colour filter rewrites the vertex colours: the whole story for solid
    // geometry and coverage text. A textured draw has its texels filtered
    // where they are generated (see filter_rgba) and passes no filter here:
    // vertices multiply texels, so filtering both would apply it twice.
    if (filter) filter_vertices(&mesh.vertices, *filter);
    if (clip) {
        // Into screen space first, then geometric clipping, innermost clip
        // outwards; opacity last. The transformed path below is folded in
        // here so the polygons and the vertices meet in one space.
        Mesh& cur = mesh;
        if (xform) {
            for (Vertex& v : cur.vertices) {
                double x = 0, y = 0;
                xform->apply(v.position.x, v.position.y, &x, &y);
                v.position = {static_cast<float>(x), static_cast<float>(y)};
            }
        }
        double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
        const auto bounds = [&] {
            x0 = y0 = 1e300;
            x1 = y1 = -1e300;
            for (const Vertex& v : cur.vertices) {
                x0 = std::min<double>(x0, v.position.x);
                y0 = std::min<double>(y0, v.position.y);
                x1 = std::max<double>(x1, v.position.x);
                y1 = std::max<double>(y1, v.position.y);
            }
        };
        bounds();
        for (const ClipNode* n = clip; n; n = n->parent.get()) {
            // Nothing of the mesh survives, or all of it does: either way the
            // per-triangle cut is skipped. A pixel of slack for the coverage
            // ramp a feathered edge carries past its nominal bounds.
            if (!n->intersects_box(x0, y0, x1, y1)) return;
            if (n->contains_box(x0 - 1, y0 - 1, x1 + 1, y1 + 1)) continue;
            static const bool clip_log = std::getenv("WEVA_CLIP_LOG") != nullptr;
            const auto clip_start = clip_log ? std::chrono::steady_clock::now() :
                                              std::chrono::steady_clock::time_point{};
            Mesh tmp;
            clip_triangles_polygon(cur.vertices, cur.indices, n->clip_shape(), &tmp);
            if (clip_log) {
                const double ms = std::chrono::duration<double,std::milli>(
                    std::chrono::steady_clock::now()-clip_start).count();
                std::fprintf(stderr,"clip: x %.3f y %.3f w %.3f h %.3f; %zu points; %zu -> %zu vertices; %zu triangles; %.4f ms\n",
                             n->min_x,n->min_y,n->max_x-n->min_x,n->max_y-n->min_y,
                             n->polygon.size(),cur.vertices.size(),tmp.vertices.size(),
                             tmp.indices.size()/3,ms);
            }
            cur = std::move(tmp);
            if (cur.empty()) return;
            bounds();
        }
        if (opacity < 1) {
            for (Vertex& v : cur.vertices) v.color.a *= static_cast<float>(std::max(0.0, opacity));
        }
        backend->render_mesh(std::move(cur.vertices), std::move(cur.indices), {0, 0}, tex);
        return;
    }
    if (opacity < 1 || xform) {
        for (Vertex& v : mesh.vertices) {
            if (opacity < 1) v.color.a *= static_cast<float>(std::max(0.0, opacity));
            if (xform) {
                double x = 0, y = 0;
                xform->apply(v.position.x, v.position.y, &x, &y);
                v.position = {static_cast<float>(x), static_cast<float>(y)};
            }
        }
    }
    backend->render_mesh(std::move(mesh.vertices), std::move(mesh.indices), {0, 0}, tex);
}

// Asks the backend to filter what it has already painted, inside `shape`.
//
// The shape goes through the same transform and the same clip stack a fill
// would, so a backdrop-filtered panel is confined by an ancestor's overflow
// exactly as its background is. The caller folds effective element opacity
// into the filtered image alpha; the backend composites that image source-over.
void filter_backdrop(Mesh&& cur, RenderInterface* backend, const BackdropEffect& effect,
                     const Transform2D* xform = nullptr, const ClipNode* clip = nullptr) {
    if (cur.empty()) return;
    if (xform) {
        for (Vertex& v : cur.vertices) {
            double x = 0, y = 0;
            xform->apply(v.position.x, v.position.y, &x, &y);
            v.position = {static_cast<float>(x), static_cast<float>(y)};
        }
    }
    for (const ClipNode* n = clip; n; n = n->parent.get()) {
        Mesh tmp;
        clip_triangles_polygon(cur.vertices, cur.indices, n->clip_shape(), &tmp);
        cur = std::move(tmp);
        if (cur.empty()) return;
    }
    backend->filter_backdrop(cur.vertices, cur.indices, effect);
}

// ---- transform (CSS Transforms L1) ---------------------------------------

bool parse_transform_uncached(const ComputedStyle* style, const LayoutContext& ctx, double font_size,
                              double width, double height, Transform2D* out);

// A box's transform, parsed once per version of its style and the inputs its
// lengths resolve against. Paint and hit testing both resolve the transform of
// every box they visit, and each resolution parsed the `transform` text into
// heap-allocated function names and looked five properties up by name: a game
// HUD placing ~100 boxes by translate() spent 18% of all its instructions in
// one hover hit test a frame doing that, for transforms that had not changed.
//
// Kept on the style (ComputedStyle::transform_memo) and validated by its
// version, which comes from a process-wide counter and moves on every write;
// a swap of contents carries the memo with them.
using TransformMemo = ComputedStyle::TransformMemo;

TransformMemo& transform_memo(const ComputedStyle* style) {
    TransformMemo& memo = style->transform_memo;
    if (memo.version != style->version()) {
        memo = TransformMemo{};
        memo.version = style->version();
    }
    return memo;
}

// Lengths in these units read font metrics the memo key does not hold.
bool metric_dependent(std::string_view v) {
    for (const char* unit : {"ch", "ex", "lh", "ic", "cap"}) {
        if (v.find(unit) != std::string_view::npos) return true;
    }
    return false;
}

// `<transform-list>` applied about `transform-origin`, as a matrix in the
// coordinates of the box's border box; identity when there is none. skew and
// matrix() are read; 3D functions are ignored.
bool parse_transform(const ComputedStyle* style, const LayoutContext& ctx, double font_size,
                     double width, double height, Transform2D* out) {
    if (!style) return parse_transform_uncached(style, ctx, font_size, width, height, out);
    TransformMemo& memo = transform_memo(style);
    if (memo.xform_known && memo.width == width && memo.height == height &&
        memo.font_size == font_size && memo.viewport_w == ctx.viewport_width_px &&
        memo.viewport_h == ctx.viewport_height_px && memo.root_font == ctx.root_font_size_px) {
        if (memo.has && out) {
            *out = Transform2D(memo.m[0], memo.m[1], memo.m[2], memo.m[3], memo.m[4], memo.m[5]);
            out->animated = style->transform_animating();
        }
        return memo.has;
    }
    static const int ids[] = {
        CssPropertyRegistry::instance().id_of("transform"),
        CssPropertyRegistry::instance().id_of("translate"),
        CssPropertyRegistry::instance().id_of("rotate"),
        CssPropertyRegistry::instance().id_of("scale"),
        CssPropertyRegistry::instance().id_of("transform-origin"),
    };
    Transform2D local;
    const bool has = parse_transform_uncached(style, ctx, font_size, width, height, &local);
    local.animated = style->transform_animating();
    if (out && has) *out = local;
    for (const int id : ids) {
        if (metric_dependent(style->get(id))) return has;
    }
    memo.xform_known = true;
    memo.width = width;
    memo.height = height;
    memo.font_size = font_size;
    memo.viewport_w = ctx.viewport_width_px;
    memo.viewport_h = ctx.viewport_height_px;
    memo.root_font = ctx.root_font_size_px;
    memo.has = has;
    const float m[6] = {local.a, local.b, local.c, local.d, local.tx, local.ty};
    std::copy(m, m + 6, memo.m);
    return has;
}

bool parse_transform_uncached(const ComputedStyle* style, const LayoutContext& ctx, double font_size,
                              double width, double height, Transform2D* out) {
    const std::string_view raw = get(style, WEVA_PROP("transform"));
    // CSS Transforms 2 §8: the individual `translate`, `rotate` and `scale`
    // properties compose with the list -- the list applies first, then
    // scale, rotate, translate -- all about the same transform-origin.
    const std::string_view translate_raw = get(style, WEVA_PROP("translate"));
    const std::string_view rotate_raw = get(style, WEVA_PROP("rotate"));
    const std::string_view scale_raw = get(style, WEVA_PROP("scale"));
    const auto set = [](std::string_view v) { return !v.empty() && v != "none"; };
    const bool has_list = set(raw);
    if (!has_list && !set(translate_raw) && !set(rotate_raw) && !set(scale_raw)) return false;
    struct Fn { std::string name; std::vector<std::string_view> args; };
    std::vector<Fn> fns;
    size_t cursor = has_list ? 0 : raw.size();
    while (cursor < raw.size()) {
        const size_t open = raw.find('(', cursor);
        if (open == std::string_view::npos) break;
        size_t close = std::string_view::npos;
        int depth = 0;
        for (size_t i = open; i < raw.size(); ++i) {
            if (raw[i] == '(') ++depth;
            else if (raw[i] == ')' && --depth == 0) { close = i; break; }
        }
        if (close == std::string_view::npos) break;
        Fn f;
        std::string_view name = raw.substr(cursor, open - cursor);
        while (!name.empty() && (name.front() == ' ' || name.front() == ',')) name.remove_prefix(1);
        while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
        f.name.assign(name);
        for (char& c : f.name) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        f.args = split_shadow_list(raw.substr(open + 1, close - open - 1), ',');
        for (std::string_view& a : f.args) {
            while (!a.empty() && a.front() == ' ') a.remove_prefix(1);
            while (!a.empty() && a.back() == ' ') a.remove_suffix(1);
        }
        fns.push_back(std::move(f));
        cursor = close + 1;
    }
    if (has_list && fns.empty() && !set(translate_raw) && !set(rotate_raw) && !set(scale_raw)) return false;
    const auto length = [&](std::string_view s, double basis) {
        const ResolvedLength r = resolve_length(s, ctx, font_size, basis);
        if (r.kind == LengthKind::Length) return r.pixels;
        if (r.kind == LengthKind::Percent) return basis * r.percent * 0.01;
        return 0.0;
    };
    const auto number = [](std::string_view s, double fallback) {
        css_number_or_percentage(s, &fallback);
        return fallback;
    };
    // A bare number reads as degrees.
    const auto angle = [](std::string_view s) {
        double degrees = 0;
        if (!css_angle(s, &degrees)) css_number(s, &degrees);
        return degrees;
    };
    // CSS applies the list right to left to a point: the last function
    // first. multiply() applies its receiver first, so fold from the end.
    Transform2D m = Transform2D::identity();
    for (size_t i = fns.size(); i-- > 0;) {
        const Fn& f = fns[i];
        Transform2D t = Transform2D::identity();
        const std::string& n = f.name;
        const size_t argc = f.args.size();
        if (n == "translate" && argc >= 1) {
            t = Transform2D::translate(static_cast<float>(length(f.args[0], width)),
                                       static_cast<float>(argc > 1 ? length(f.args[1], height) : 0.0));
        } else if (n == "translatex" && argc >= 1) {
            t = Transform2D::translate(static_cast<float>(length(f.args[0], width)), 0);
        } else if (n == "translatey" && argc >= 1) {
            t = Transform2D::translate(0, static_cast<float>(length(f.args[0], height)));
        } else if (n == "scale" && argc >= 1) {
            const double sx = number(f.args[0], 1);
            t = Transform2D::scale(static_cast<float>(sx),
                                   static_cast<float>(argc > 1 ? number(f.args[1], 1) : sx));
        } else if (n == "scalex" && argc >= 1) {
            t = Transform2D::scale(static_cast<float>(number(f.args[0], 1)), 1);
        } else if (n == "scaley" && argc >= 1) {
            t = Transform2D::scale(1, static_cast<float>(number(f.args[0], 1)));
        } else if (n == "rotate" && argc >= 1) {
            t = Transform2D::rotate(angle(f.args[0]));
        } else if (n == "skewx" && argc >= 1) {
            t = Transform2D(1, 0, static_cast<float>(std::tan(angle(f.args[0]) * 3.14159265358979323846 / 180)), 1, 0, 0);
        } else if (n == "skewy" && argc >= 1) {
            t = Transform2D(1, static_cast<float>(std::tan(angle(f.args[0]) * 3.14159265358979323846 / 180)), 0, 1, 0, 0);
        } else if (n == "skew" && argc >= 1) {
            const double ax = angle(f.args[0]), ay = argc > 1 ? angle(f.args[1]) : 0;
            t = Transform2D(1, static_cast<float>(std::tan(ay * 3.14159265358979323846 / 180)),
                            static_cast<float>(std::tan(ax * 3.14159265358979323846 / 180)), 1, 0, 0);
        } else if (n == "matrix" && argc >= 6) {
            t = Transform2D(static_cast<float>(number(f.args[0], 1)), static_cast<float>(number(f.args[1], 0)),
                            static_cast<float>(number(f.args[2], 0)), static_cast<float>(number(f.args[3], 1)),
                            static_cast<float>(number(f.args[4], 0)), static_cast<float>(number(f.args[5], 0)));
        } else if ((n == "translate3d" && argc >= 2) || n == "translatez" || (n == "scale3d" && argc >= 2) ||
                   n == "scalez" || n == "rotatex" || n == "rotatey" || n == "rotatez" ||
                   (n == "rotate3d" && argc >= 4) || (n == "matrix3d" && argc >= 16) || n == "perspective") {
            // CSS Transforms 2 functions, projected onto the plane the way
            // Chrome shows them with no perspective: the z component and
            // depth are dropped, and a rotation about an in-plane axis
            // foreshortens by its cosine. perspective() itself is not affine
            // and stays a no-op, so a `translate3d(x, y, 0)` card still lands
            // where the author put it instead of not moving at all.
            const double kPi = 3.14159265358979323846;
            if (n == "translate3d") {
                t = Transform2D::translate(static_cast<float>(length(f.args[0], width)),
                                           static_cast<float>(length(f.args[1], height)));
            } else if (n == "scale3d") {
                t = Transform2D::scale(static_cast<float>(number(f.args[0], 1)),
                                       static_cast<float>(number(f.args[1], 1)));
            } else if (n == "rotatez" && argc >= 1) {
                t = Transform2D::rotate(angle(f.args[0]));
            } else if (n == "rotatex" && argc >= 1) {
                t = Transform2D::scale(1, static_cast<float>(std::cos(angle(f.args[0]) * kPi / 180)));
            } else if (n == "rotatey" && argc >= 1) {
                t = Transform2D::scale(static_cast<float>(std::cos(angle(f.args[0]) * kPi / 180)), 1);
            } else if (n == "rotate3d") {
                // Rodrigues' rotation about the unit axis, top-left 2x2 kept.
                double kx = number(f.args[0], 0), ky = number(f.args[1], 0), kz = number(f.args[2], 0);
                const double len = std::sqrt(kx * kx + ky * ky + kz * kz);
                if (len > 0) {
                    kx /= len; ky /= len; kz /= len;
                    const double rad = angle(f.args[3]) * kPi / 180;
                    const double c = std::cos(rad), sn = std::sin(rad), v = 1 - c;
                    t = Transform2D(static_cast<float>(c + kx * kx * v), static_cast<float>(ky * kx * v + kz * sn),
                                    static_cast<float>(kx * ky * v - kz * sn), static_cast<float>(c + ky * ky * v),
                                    0, 0);
                }
            } else if (n == "matrix3d") {
                // Column-major m11..m44; the affine 2D part is m11 m12 m21 m22
                // and the translation m41 m42.
                t = Transform2D(static_cast<float>(number(f.args[0], 1)), static_cast<float>(number(f.args[1], 0)),
                                static_cast<float>(number(f.args[4], 0)), static_cast<float>(number(f.args[5], 1)),
                                static_cast<float>(number(f.args[12], 0)), static_cast<float>(number(f.args[13], 0)));
            }
            // translateZ, scaleZ and perspective: identity.
        } else {
            continue;   // an unknown function: no effect
        }
        m = m.multiply(t);
    }
    // The individual properties, in the specification's order after the list.
    if (set(scale_raw)) {
        // `scale: <number-or-percentage>{1,3}`; the third (z) is dropped.
        const std::vector<std::string_view> toks = split_shadow_list(scale_raw, ' ');
        if (!toks.empty()) {
            const double sx = number(toks[0], 1);
            const double sy = toks.size() > 1 ? number(toks[1], 1) : sx;
            m = m.multiply(Transform2D::scale(static_cast<float>(sx), static_cast<float>(sy)));
        }
    }
    if (set(rotate_raw)) {
        // `rotate: <angle> | [ x | y | z | <number>{3} ] && <angle>`; the
        // angle may come first or last. Projected like the 3D functions.
        std::vector<std::string_view> toks = split_shadow_list(rotate_raw, ' ');
        double deg = 0;
        bool turned = false;
        std::vector<std::string_view> axis;
        for (size_t i = 0; i < toks.size(); ++i) {
            // `0 0 1 45deg`: a 0 is an angle only when nothing else is.
            double ignored = 0;
            const bool last = i + 1 == toks.size();
            if (!turned && css_angle(toks[i], &deg) && (last || !css_number(toks[i], &ignored))) turned = true;
            else axis.push_back(toks[i]);
        }
        if (turned) {
            const double kPi = 3.14159265358979323846;
            if (axis.empty() || (axis.size() == 1 && axis[0] == "z")) {
                m = m.multiply(Transform2D::rotate(deg));
            } else if (axis.size() == 1 && axis[0] == "x") {
                m = m.multiply(Transform2D::scale(1, static_cast<float>(std::cos(deg * kPi / 180))));
            } else if (axis.size() == 1 && axis[0] == "y") {
                m = m.multiply(Transform2D::scale(static_cast<float>(std::cos(deg * kPi / 180)), 1));
            } else if (axis.size() == 3) {
                double kx = number(axis[0], 0), ky = number(axis[1], 0), kz = number(axis[2], 0);
                const double len = std::sqrt(kx * kx + ky * ky + kz * kz);
                if (len > 0) {
                    kx /= len; ky /= len; kz /= len;
                    const double rad = deg * kPi / 180;
                    const double c = std::cos(rad), sn = std::sin(rad), v = 1 - c;
                    m = m.multiply(Transform2D(static_cast<float>(c + kx * kx * v), static_cast<float>(ky * kx * v + kz * sn),
                                               static_cast<float>(kx * ky * v - kz * sn), static_cast<float>(c + ky * ky * v),
                                               0, 0));
                }
            }
        }
    }
    if (set(translate_raw)) {
        // `translate: <length-percentage> [<length-percentage> <length>?]?`;
        // percentages against the box, the third (z) dropped.
        const std::vector<std::string_view> toks = split_shadow_list(translate_raw, ' ');
        if (!toks.empty()) {
            const double tx = length(toks[0], width);
            const double ty = toks.size() > 1 ? length(toks[1], height) : 0.0;
            m = m.multiply(Transform2D::translate(static_cast<float>(tx), static_cast<float>(ty)));
        }
    }
    // transform-origin, default 50% 50%; keywords and one-value forms.
    double ox = width * 0.5, oy = height * 0.5;
    const std::string_view origin_raw = get(style, WEVA_PROP("transform-origin"));
    if (!origin_raw.empty()) {
        std::vector<std::string_view> toks = split_shadow_list(origin_raw, ' ');
        const auto axis = [&](std::string_view s, double extent, bool horizontal) {
            if (s == "center") return extent * 0.5;
            if (s == (horizontal ? "left" : "top")) return 0.0;
            if (s == (horizontal ? "right" : "bottom")) return extent;
            return length(s, extent);
        };
        if (!toks.empty()) {
            std::string_view a = toks[0], b = toks.size() > 1 ? toks[1] : std::string_view("center");
            if (a == "top" || a == "bottom" || b == "left" || b == "right") std::swap(a, b);
            ox = axis(a, width, true);
            oy = axis(b, height, false);
        }
    }
    *out = Transform2D::translate(static_cast<float>(-ox), static_cast<float>(-oy))
               .multiply(m)
               .multiply(Transform2D::translate(static_cast<float>(ox), static_cast<float>(oy)));
    return true;
}

float srgb_to_linear_f(float v) {
    if (v <= 0) return 0;
    if (v >= 1) return 1;
    return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
}

bool clips_background_to_text(const ComputedStyle* style) {
    // The prefixed name is not a registered property, so it is found among
    // the custom ones by name; only the standard one can be read by id. Those
    // are inherited, and this one must not be.
    static const int standard = CssPropertyRegistry::instance().id_of("background-clip");
    constexpr std::string_view prefixed = "-webkit-background-clip";
    return style && (style->get(standard) == "text" ||
                     (style->contains_own(prefixed) && style->get(prefixed) == "text"));
}

// `filter: blur(<length>)` — the one filter painted; the rest pass through.
// `property` is "filter" or "backdrop-filter", which share a grammar.
double blur_filter_radius(const ComputedStyle* style, const LayoutContext& ctx, double font_size,
                          const char* property = "filter") {
    const std::string_view raw = get(style, property);
    const size_t at = raw.find("blur(");
    if (at == std::string_view::npos) return 0;
    size_t close = at + 5;
    for (int depth = 1; close < raw.size(); ++close) {
        if (raw[close] == '(') ++depth;
        else if (raw[close] == ')' && --depth == 0) break;
    }
    if (close == raw.size()) return 0;
    std::string_view arg = raw.substr(at + 5, close - at - 5);
    while (!arg.empty() && arg.front() == ' ') arg.remove_prefix(1);
    const ResolvedLength r = resolve_length(arg, ctx, font_size, std::nullopt);
    return r.kind == LengthKind::Length ? std::max(0.0, r.pixels) : 0;
}

// ---- box-shadow (CSS Backgrounds L3 §7.1), text-shadow and drop-shadow() ---

struct Shadow {
    double x = 0, y = 0, blur = 0, spread = 0;
    LinearColor color;
    bool inset = false;
};

std::vector<std::string_view> split_shadow_list(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '(') ++depth;
        else if (c == ')') { if (depth > 0) --depth; }
        else if (depth == 0 && (sep == ' ' ? (c == ' ' || c == '\t' || c == '\n') : c == sep)) {
            if (i > start) out.push_back(s.substr(start, i - start));
            start = i + 1;
        }
    }
    if (start < s.size()) out.push_back(s.substr(start));
    return out;
}

bool ci_equal(std::string_view a, std::string_view b);   // defined with the form controls below

// `[inset] <x> <y> [<blur> [<spread>]] [<color>]`, colour anywhere; a missing
// colour is currentcolor.
bool read_shadow(std::string_view text, const LayoutContext& ctx, double font_size, const LinearColor& current,
                 Shadow* out) {
    out->color = current;
    double lengths[4] = {0, 0, 0, 0};
    size_t count = 0;
    for (std::string_view tok : split_shadow_list(text, ' ')) {
        if (tok == "inset") { out->inset = true; continue; }
        const ResolvedLength r = resolve_length(tok, ctx, font_size, std::nullopt);
        if (r.kind == LengthKind::Length) {
            if (count == 4) return false;
            lengths[count++] = r.pixels;
            continue;
        }
        if (ci_equal(tok, "currentcolor")) continue;
        CssParseError err;
        CssValuePtr v = parse_css_value(tok, &err);
        if (!v || v->kind() != CssValueKind::Color) return false;
        const auto& c = static_cast<const CssColor&>(*v);
        out->color = LinearColor::from_srgb(c.r, c.g, c.b, c.a);
    }
    out->x = lengths[0];
    out->y = lengths[1];
    out->blur = std::max(0.0, lengths[2]);
    out->spread = lengths[3];
    return count >= 2;
}

// Anything unreadable drops the whole list, as the cascade would.
std::vector<Shadow> parse_shadows(const ComputedStyle* style, PropertyName property, const LayoutContext& ctx,
                                  double font_size, const LinearColor& current) {
    std::vector<Shadow> out;
    const std::string_view raw = get(style, property);
    if (raw.empty() || raw == "none") return out;
    for (std::string_view layer : split_shadow_list(raw, ',')) {
        Shadow sh;
        if (!read_shadow(layer, ctx, font_size, current, &sh)) return {};
        if (sh.color.a > 0) out.push_back(sh);
    }
    return out;
}

std::vector<Shadow> parse_box_shadows(const ComputedStyle* style, const LayoutContext& ctx,
                                      double font_size, const LinearColor& current) {
    return parse_shadows(style, WEVA_PROP("box-shadow"), ctx, font_size, current);
}

std::vector<Shadow> parse_text_shadows(const ComputedStyle* style, const LayoutContext& ctx,
                                       double font_size, const LinearColor& current) {
    return parse_shadows(style, WEVA_PROP("text-shadow"), ctx, font_size, current);
}

BorderRadii grow_radii(const BorderRadii& r, double d) {
    const auto g = [d](const CornerRadius& c) {
        return CornerRadius(std::max(0.0, c.x_radius + d), std::max(0.0, c.y_radius + d));
    };
    return BorderRadii(g(r.top_left), g(r.top_right), g(r.bottom_right), g(r.bottom_left));
}

// Coverage of a Gaussian-blurred straight edge at signed distance `e` outside
// it, for the blur's sigma (blur radius / 2, the convention Blink uses).
double blurred_coverage(double e, double sigma) {
    // `e <= 0`, not `e < 0`. With no blur the layer loop evaluates this at
    // exactly e == 0 — the hard edge itself — and a strict `<` called it
    // uncovered, so `target` came out 0, the layer failed the
    // `target <= accumulated` test, and a spread-only shadow like
    // `0 0 0 20px rgba(0,0,0,0.55)` drew NOTHING. Chrome draws a hard ring
    // there: 115/255 against white, which is exactly 0.55 of black over it.
    if (sigma <= 0) return e <= 0 ? 1.0 : 0.0;
    return 0.5 * std::erfc(e / (sigma * 1.4142135623730951));
}

// The blur is approximated with K nested shapes drawn outermost first, each
// with the alpha that brings the accumulated coverage to the Gaussian's value
// at its edge. No blur pass exists in the canvas, so K sets how smooth the
// falloff reads: one layer per ~2px of blur, since a step wider than that
// shows as a visible band. A fixed K = 12 was smooth at the 6-24px radii most
// samples use, but quests' `0 34px 90px` shadow banded into 12 grey rings.
// Clamped so a small shadow stays cheap and a huge one stays bounded.
int shadow_layers(double blur) {
    if (blur <= 0) return 1;
    const int k = static_cast<int>(std::lround(blur * 0.5));
    return std::min(48, std::max(12, k));
}


// One blurred outer shadow, as a single textured quad.
//
// The alternative below draws it as up to 48 nested rings, each tessellated,
// clipped and copied into a draw of its own. That was over half of a paint
// pass on a page with shadows -- hud spends 1.0 ms of its 1.9 ms there, and 80
// of its 187 draws are shadow rings -- and it BANDS, which is why the ring
// count had to be raised until quests' `0 34px 90px` stopped showing twelve
// grey steps.
//
// A real Gaussian costs one rasterize, one blur and one quad, and the result is
// cached on everything that decides its texels, so a repaint that did not
// change the shadow does not redo any of it.
//
// Returns false when it cannot -- no backend, a degenerate box, a texture that
// would be absurd -- and the ring path takes over.
bool paint_blurred_box_shadow(const Shadow& sh, const Rect& border_box, const BorderRadii& radii,
                              const LayoutContext& ctx, double font_size,
                              const PaintContext& paint, double opacity, const Transform2D* xf,
                              const ClipNode* clip, const ColorFilter* filter) {
    if (!paint.backend || sh.blur <= 0) return false;
    if (border_box.width <= 0 || border_box.height <= 0) return false;

    // The shape the shadow is cast from: the border box, moved by the offset
    // and grown by the spread, with its radii grown to match.
    const double grow = sh.spread;
    const Rect shape(border_box.x + sh.x - grow, border_box.y + sh.y - grow,
                     border_box.width + 2 * grow, border_box.height + 2 * grow);
    if (shape.width <= 0 || shape.height <= 0) return false;
    const BorderRadii shape_radii =
        clamp_radii_to_rect(grow_radii(radii, grow), shape.width, shape.height);
    // And the shape that gets punched out of it, clamped to the box it belongs
    // to. Clamping is not a tidy-up here: a radius larger than the box -- a
    // pill states `border-radius: 999px` -- makes the corner ellipse enormous,
    // and the coverage test then reports the box's own CENTRE as outside it.
    // Nothing was knocked out at all, and every neon panel wore its glow as a
    // flat wash across its face.
    const BorderRadii box_radii =
        clamp_radii_to_rect(radii, border_box.width, border_box.height);

    // A filter rewrites the shadow's colour; it is flat, so filtering it here
    // is the same as filtering every texel and costs one call.
    const LinearColor col = filter ? filter_color(sh.color, *filter) : sh.color;
    if (col.a <= 0) return true;   // nothing to draw, but handled

    const double sigma = sh.blur * 0.5;
    const double pad_px = std::ceil(3 * sigma);
    const double full_w = shape.width + 2 * pad_px, full_h = shape.height + 2 * pad_px;
    const double scale = std::min(1.0, 1024.0 / std::max(full_w, full_h));
    const int tex_w = std::max(1, static_cast<int>(std::ceil(full_w * scale)));
    const int tex_h = std::max(1, static_cast<int>(std::ceil(full_h * scale)));
    const int pad = static_cast<int>(std::round(pad_px * scale));
    if (tex_w - 2 * pad < 1 || tex_h - 2 * pad < 1) return false;

    std::string key;
    TextureHandle tex;
    if (paint.texture_cache) {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "bs|%.3f;%.3f;%.3f;%.3f;%.3f;%.3f;%.4f;%.4f;%.4f;%.4f;%d;%d;%d|",
                      border_box.width, border_box.height, sh.x, sh.y, sh.blur, sh.spread, col.r,
                      col.g, col.b, col.a, tex_w, tex_h, pad);
        key = buf;
        for (const CornerRadius* c : {&radii.top_left, &radii.top_right, &radii.bottom_right,
                                      &radii.bottom_left}) {
            std::snprintf(buf, sizeof(buf), "%.3f,%.3f;", c->x_radius, c->y_radius);
            key += buf;
        }
        tex = paint.texture_cache->get(key);
    }

    if (!tex) {
        ++g_paint_profile.shadow_textures;
        const Rect box = border_box;
        const Shadow cast = sh;
        // A wide blur is drawn on a coarser grid and resampled; see ReducedBlur.
        const ReducedBlur grid = reduced_blur_grid(tex_w - 2 * pad, tex_h - 2 * pad, sigma * scale);
        const int raster_w = grid.reduced ? grid.width() : tex_w;
        const int raster_h = grid.reduced ? grid.height() : tex_h;
        const int raster_pad = grid.reduced ? grid.pad : pad;
        // Resolved here: the job runs off this thread, and resolving parses.
        const std::shared_ptr<const BackgroundPlan> plan = prepare_background_padded(
            {}, col, shape.width, shape.height, raster_w, raster_h, raster_pad, ctx, font_size);
        // Everything a shadow's pixels depend on is in its key.
        const std::string shared_key = key.empty() ? std::string() : "shadow|" + key;
        tex = make_texture(paint, tex_w, tex_h, "shadow",
                           raster_cost(*plan) + blur_cost(raster_w, raster_h, 1) +
                               (grid.reduced ? upsample_cost(tex_w, tex_h) : 0) + coverage_cost(tex_w, tex_h),
                           shared_key, [=](std::vector<uint8_t>* out) {
            std::vector<uint8_t>& rgba = *out;
            std::vector<uint8_t> coarse;
            std::vector<uint8_t>& raster = grid.reduced ? coarse : rgba;
            {
                ProfileScope r(&g_paint_profile.shadow_raster);
                rasterize_background_padded(*plan, raster_w, raster_h, raster_pad, &shape_radii, &raster);
            }
            {
                ProfileScope b(&g_paint_profile.shadow_blur);
                blur_flat_rgba(&raster, raster_w, raster_h, grid.reduced ? grid.sigma() : sigma * scale);
                if (grid.reduced) upsample_blurred(coarse, grid, tex_w, tex_h, pad, &rgba);
            }
            ProfileScope punch(&g_paint_profile.shadow_punch);

            // CSS Backgrounds L3 §7.1: an outer shadow is not painted inside the
            // border box. The ring path did this by never drawing there; here the
            // blurred image is punched through, which is the same thing and keeps
            // the soft edge the blur put on it.
            const double inv = scale > 0 ? 1.0 / scale : 0.0;
            // Rows are independent; see parallel.h.
            parallel_ranges(tex_h, 1, static_cast<long long>(tex_w) * tex_h, 1 << 16,
                            [&](int row_begin, int row_end) {
                for (int ty = row_begin; ty < row_end; ++ty) {
                    const double sy = (ty - pad + 0.5) * inv;
                    const double by = sy + cast.y - grow;
                    if (by < -1 || by > box.height + 1) continue;
                    for (int tx = 0; tx < tex_w; ++tx) {
                        const double sx = (tx - pad + 0.5) * inv;
                        const double bx = sx + cast.x - grow;
                        const double cov = rounded_rect_coverage(bx, by, box.width,
                                                                 box.height, &box_radii);
                        if (cov <= 0) continue;
                        uint8_t& a = rgba[(static_cast<size_t>(ty) * tex_w + tx) * 4 + 3];
                        a = static_cast<uint8_t>(a * (1.0 - cov) + 0.5);
                    }
                }
            });
        });
        if (paint.texture_cache && !key.empty()) paint.texture_cache->put(key, tex);
        else if (paint.owned_textures) paint.owned_textures->push_back(tex);
    }

    const Rect area(shape.x - pad_px, shape.y - pad_px, full_w, full_h);
    Mesh mesh;
    // The blurred image carries its own soft edge; a feather would blur an
    // already blurred boundary.
    tessellate_rect(area, LinearColor::white(), &mesh, false);
    for (Vertex& v : mesh.vertices) {
        v.tex_coord = {static_cast<float>((v.position.x - area.x) / area.width),
                       static_cast<float>((v.position.y - area.y) / area.height)};
    }
    draw_mesh(std::move(mesh), paint.backend, tex, opacity, xf, clip);
    return true;
}

void paint_outer_shadows(const std::vector<Shadow>& shadows, const Rect& border_box,
                         const BorderRadii& radii, const LayoutContext& ctx, double font_size,
                         const PaintContext& paint, double opacity,
                         const Transform2D* xf = nullptr, const ClipNode* clip = nullptr,
                         const ColorFilter* filter = nullptr) {
    RenderInterface* backend = paint.backend;
    ProfileScope prof(&g_paint_profile.shadows);
    for (size_t s = shadows.size(); s-- > 0;) {   // first shadow on top
        const Shadow& sh = shadows[s];
        if (sh.inset) continue;
        if (paint_blurred_box_shadow(sh, border_box, radii, ctx, font_size, paint, opacity, xf,
                                     clip, filter)) {
            continue;
        }
        const double sigma = sh.blur * 0.5;
        const int layers = shadow_layers(sh.blur);
        double accumulated = 0;
        for (int k = 0; k < layers; ++k) {
            // Extents run from +blur (nothing) to -blur (fully covered).
            const double e = sh.blur > 0 ? sh.blur * (1.0 - 2.0 * (k + 0.5) / layers) : 0.0;
            const double target = sh.color.a * blurred_coverage(e, sigma);
            if (target <= accumulated) continue;
            const double alpha = (target - accumulated) / (1.0 - accumulated);
            accumulated = target;
            const double grow = sh.spread + e;
            Rect r(border_box.x + sh.x - grow, border_box.y + sh.y - grow,
                   border_box.width + 2 * grow, border_box.height + 2 * grow);
            if (r.width <= 0 || r.height <= 0) continue;
            LinearColor c = sh.color;
            c.a = static_cast<float>(std::min(1.0, alpha));

            // CSS Backgrounds L3 §7.1: an outer shadow is drawn OUTSIDE the
            // border edge only. Filling the whole rect is invisible under an
            // opaque background but wrong under anything else — vendor's cards
            // are `rgba(22, 16, 40, 0.92)`, so 8% of the shadow showed through
            // and tinted each one by its rarity glow, where Chrome renders them
            // flat.
            //
            // The knockout is the ring a border already tessellates. The widths
            // are how far the shadow rect reaches past the border box on each
            // side, which an offset makes asymmetric and can drive to zero on
            // the side the shadow moves away from.
            //
            // This failed twice before, losing every shadow OUTSIDE the box as
            // well. The cause was not here: tessellate_border returned an EMPTY
            // mesh whenever a corner was rounded on the outer outline and square
            // on the inner one, which is exactly this shape, since the grown
            // radius equals the width. Fixed in tessellate.cpp.
            const double left = std::max(0.0, border_box.x - r.x);
            const double top = std::max(0.0, border_box.y - r.y);
            const double right =
                std::max(0.0, (r.x + r.width) - (border_box.x + border_box.width));
            const double bottom =
                std::max(0.0, (r.y + r.height) - (border_box.y + border_box.height));
            if (left <= 0 && top <= 0 && right <= 0 && bottom <= 0) continue;
            const LinearColor ring[4] = {c, c, c, c};
            Mesh mesh;
            ++g_paint_profile.shadow_layers;
            {
                ProfileScope t(&g_paint_profile.shadow_tess);
                tessellate_border(r, clamp_radii_to_rect(grow_radii(radii, grow), r.width, r.height),
                                  top, right, bottom, left, ring, &mesh);
            }
            {
                ProfileScope d(&g_paint_profile.shadow_draw);
                draw_mesh(std::move(mesh), backend, {}, opacity, xf, clip, filter);
            }
        }
    }
}

// An inset shadow darkens the padding box from its edges inward; the offset
// deepens the sides it points away from. Rendered as nested frames.
void paint_inset_shadows(const std::vector<Shadow>& shadows, const Rect& padding_box,
                         const BorderRadii& radii, RenderInterface* backend, double opacity,
                         const Transform2D* xf = nullptr, const ClipNode* clip = nullptr,
                         const ColorFilter* filter = nullptr) {
    for (size_t s = shadows.size(); s-- > 0;) {
        const Shadow& sh = shadows[s];
        if (!sh.inset) continue;
        const double sigma = sh.blur * 0.5;
        const int layers = shadow_layers(sh.blur);
        double accumulated = 0;
        for (int k = 0; k < layers; ++k) {
            const double e = sh.blur > 0 ? sh.blur * (1.0 - 2.0 * (k + 0.5) / layers) : 0.0;
            // `e`, NOT `-e`, exactly as the outset loop above has it. A frame
            // of thickness `spread + e` reaches depth `e` past the spread, and
            // the Gaussian's value THERE is what the accumulated coverage
            // should reach -- faint for a deep frame, dense for a shallow one.
            //
            // Negated, the thickest frame came out fully dense on its first
            // iteration, every later frame failed the `target <= accumulated`
            // test below, and the whole blur collapsed to ONE hard-edged frame
            // a blur-radius thick. `inset 0 0 40px` drew a 40px rectangle with
            // a crisp inner edge instead of a soft falloff -- which is what the
            // two lines below already say it should not.
            const double target = sh.color.a * blurred_coverage(e, sigma);
            // The frames run thickest (faint) to thinnest (dense): at depth
            // t inside the edge only the frames at least t thick cover it.
            const double thickness = sh.spread + e;
            const double top = std::max(0.0, thickness + sh.y);
            const double bottom = std::max(0.0, thickness - sh.y);
            const double left = std::max(0.0, thickness + sh.x);
            const double right = std::max(0.0, thickness - sh.x);
            if (top + bottom + left + right <= 0) { continue; }
            if (target <= accumulated) continue;
            const double alpha = (target - accumulated) / (1.0 - accumulated);
            accumulated = target;
            LinearColor c = sh.color;
            c.a = static_cast<float>(std::min(1.0, alpha));
            const LinearColor colors[4] = {c, c, c, c};
            Mesh mesh;
            tessellate_border(padding_box, radii, std::min(top, padding_box.height),
                              std::min(right, padding_box.width), std::min(bottom, padding_box.height),
                              std::min(left, padding_box.width), colors, &mesh);
            draw_mesh(std::move(mesh), backend, {}, opacity, xf, clip, filter);
        }
    }
}

bool clips_children(const ComputedStyle* style) {
    static const int overflow_x = CssPropertyRegistry::instance().id_of("overflow-x");
    static const int overflow_y = CssPropertyRegistry::instance().id_of("overflow-y");
    if (!style) return false;
    for (const int prop : {overflow_x, overflow_y}) {
        const std::string_view v = style->get(prop);
        if (v == "hidden" || v == "clip" || v == "auto" || v == "scroll") return true;
    }
    return false;
}


// Exact scalar encoding for cache inputs: rounding fractional sizes or filter
// values could alias textures that rasterize to different pixels.
template<class T> void append_texture_input(std::string& key, T value) {
    key.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

void append_image_versions(std::string& key, const std::vector<BackgroundLayer>& layers) {
    for (const auto& layer : layers) {
        if (!layer.url.empty()) append_texture_input(key, layer.image ? layer.image->resource_version : uint64_t{0});
    }
}

// Texels that went through a colour filter are not those of the same picture
// without it.
void append_filter_input(std::string& key, const ColorFilter* filter) {
    append_texture_input(key, filter != nullptr);
    if (!filter) return;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) append_texture_input(key, filter->m[r][c]);
        append_texture_input(key, filter->add[r]);
    }
    append_texture_input(key, filter->alpha);
}

// <img> uses the same rasterizer as layered backgrounds, but its inputs come
// from src/object-fit/object-position. Own the key; never retain image pointers.
std::string replaced_image_key(const BackgroundLayer& layer, const Rect& area,
                              int tex_w, int tex_h, const LayoutContext& ctx,
                              double font_size, const ColorFilter* filter) {
    std::string key("img|");
    key.reserve(256 + layer.url.size());
    append_texture_input(key, layer.image ? layer.image->resource_version : uint64_t{0});
    const auto text = [&](std::string_view value) {
        append_texture_input(key, value.size());
        key.append(value);
    };
    text(layer.url); text(layer.pos_x); text(layer.pos_y);
    text(layer.size_x); text(layer.size_y);
    append_texture_input(key, area.width); append_texture_input(key, area.height);
    append_texture_input(key, tex_w); append_texture_input(key, tex_h);
    append_texture_input(key, font_size);
    append_texture_input(key, ctx.root_font_size_px);
    append_texture_input(key, ctx.root_line_height_px);
    append_texture_input(key, ctx.viewport_width_px);
    append_texture_input(key, ctx.viewport_height_px);
    append_texture_input(key, ctx.dpi_pixels_per_inch);
    append_filter_input(key, filter);
    return key;
}

// Everything that decides a rasterized layer's pixels, as a string. Cheap
// beside the rasterization it avoids -- which is a texel per pixel of the box,
// and viewport-sized for the canvas.
std::string background_key(const ComputedStyle* style, const LinearColor& color, double w,
                           double h, const BorderRadii& radii, double font_size, double blur,
                           const ColorFilter* filter,
                           const std::vector<BackgroundLayer>* layers, int tex_w, int tex_h) {
    std::string k;
    k.reserve(128);
    const auto num = [&](double v) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.3f;", v);
        k += buf;
    };
    // The texture's own resolution is always part of the key: two boxes that
    // rasterize to different texel grids are different textures whatever else
    // they share. Above 1024 it saturates, which is exactly where a texture is
    // expensive enough for the sharing to matter.
    num(tex_w);
    num(tex_h);
    // The box's SIZE is part of it only when the picture depends on the size.
    //
    // A gradient written entirely in percentages resolves to the same texels at
    // any box size, so carrying the width and height here turned every resize
    // into a full re-rasterization for nothing. A blurred background is the
    // exception: its padding and its corner coverage are in absolute pixels.
    const bool size_free =
        blur == 0 && layers && !layers->empty() && background_size_independent(*layers);
    if (!size_free) {
        num(w);
        num(h);
    }
    num(font_size);
    num(blur);
    num(color.r);
    num(color.g);
    num(color.b);
    num(color.a);
    // Only the blurred path rasterizes the corners into the texture; the plain
    // one gets its coverage from the mesh and never passes the radii to the
    // rasterizer at all, so keying on them there is a miss for a difference the
    // texels cannot have.
    if (blur > 0) {
        const CornerRadius corners[4] = {radii.top_left, radii.top_right, radii.bottom_right,
                                         radii.bottom_left};
        for (const CornerRadius& c : corners) {
            num(c.x_radius);
            num(c.y_radius);
        }
    }
    // The raw CSS decides the layers, and it is already a string. Keying on the
    // parsed form would mean serialising every gradient stop by hand and
    // getting it wrong the first time a property grew a field.
    for (const char* prop : {"background-image", "background-position", "background-size",
                             "background-repeat", "background-blend-mode", "background-attachment",
                             "mask-image", "mask-position", "mask-size", "mask-repeat", "mask-mode",
                             "color"}) {
        k += get(style, prop);
        k += '|';
    }
    // A fixed or local layer's picture depends on where the box is and how
    // far it has scrolled, which the style text cannot say.
    if (layers) {
        for (const BackgroundLayer& l : *layers) {
            if (!l.attachment_fixed && !l.attachment_local) continue;
            num(l.area_w);
            num(l.area_h);
            num(l.shift_x);
            num(l.shift_y);
        }
    }
    if (filter) append_filter_input(k, filter);
    return k;
}


// Where paint is: the accumulated opacity and the scissor in force.
struct PaintState {
    double opacity = 1;
    std::optional<Recti> scissor;
    bool transformed = false;
    Transform2D xform;   // accumulated, in absolute coordinates
    std::shared_ptr<const ClipNode> clip;
    std::shared_ptr<const ColorFilter> filter;
    std::shared_ptr<const OverflowClip> overflow;
    BoxId absolute_cb = kNoBox, fixed_cb = kNoBox;
    // `mix-blend-mode` in effect: an element's mode applies to every draw of
    // its subtree, which is the group-blend of CSS Compositing 1 §6 to the
    // extent per-draw blending can express it (exact where the subtree's
    // draws do not overlap each other).
    BlendMode blend = BlendMode::Normal;
    // The nearest block with `background-clip: text`, and its border box: the
    // text below shows that background.
    BoxId text_clip = kNoBox;
    Rect text_clip_area;
    // The blocks around whose text-decoration goes through this one's text.
    std::shared_ptr<const DecoratingBlock> decorated_by;
};

std::string_view trim_view(std::string_view s);
std::vector<std::string_view> split_ws(std::string_view s);

// The colour functions and drop-shadow()s of a `filter` list, in order.
// Returns false when the list has none of them.
bool parse_color_filter(const ComputedStyle* style, const LayoutContext& ctx, double font_size,
                        ColorFilter* out, std::vector<Shadow>* drop_shadows,
                        const char* property = "filter") {
    const std::string_view raw = get(style, property);
    if (raw.empty() || ci_equal(raw, "none")) return false;
    bool any = false;
    size_t i = 0;
    while (i < raw.size()) {
        const size_t open = raw.find('(', i);
        if (open == std::string_view::npos) break;
        size_t depth = 1, close = open + 1;
        while (close < raw.size() && depth > 0) {
            if (raw[close] == '(') ++depth;
            else if (raw[close] == ')') --depth;
            ++close;
        }
        std::string name(trim_view(raw.substr(i, open - i)));
        for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const std::string_view arg = trim_view(raw.substr(open + 1, close - open - 2));
        i = close;
        // Without an argument every one of them is at its full strength.
        const auto number = [&] {
            double amount = 1;
            css_number_or_percentage(arg, &amount);
            return std::max(0.0, amount);
        };
        ColorFilter f;
        bool colour = true;
        if (name == "brightness") {
            const float k = static_cast<float>(number());
            for (int r = 0; r < 3; ++r) f.m[r][r] = k;
        } else if (name == "contrast") {
            const float k = static_cast<float>(number());
            for (int r = 0; r < 3; ++r) { f.m[r][r] = k; f.add[r] = 0.5f - 0.5f * k; }
        } else if (name == "grayscale" || name == "saturate" || name == "sepia") {
            double amount = number();
            if (name != "saturate") amount = std::min(1.0, amount);
            const float s = static_cast<float>(name == "saturate" ? amount : 1 - amount);
            if (name == "sepia") {
                // §8.1 sepia matrix, interpolated toward identity by (1 - amount).
                const float a = static_cast<float>(amount);
                const float sep[3][3] = {{0.393f, 0.769f, 0.189f}, {0.349f, 0.686f, 0.168f},
                                         {0.272f, 0.534f, 0.131f}};
                for (int r = 0; r < 3; ++r) {
                    for (int c = 0; c < 3; ++c) f.m[r][c] = (r == c ? 1 - a : 0) + a * sep[r][c];
                }
            } else {
                // §8.1 saturate / grayscale share the luminance-weighted matrix.
                const float lr = 0.2126f, lg = 0.7152f, lb = 0.0722f;
                f.m[0][0] = lr + (1 - lr) * s; f.m[0][1] = lg - lg * s;       f.m[0][2] = lb - lb * s;
                f.m[1][0] = lr - lr * s;       f.m[1][1] = lg + (1 - lg) * s; f.m[1][2] = lb - lb * s;
                f.m[2][0] = lr - lr * s;       f.m[2][1] = lg - lg * s;       f.m[2][2] = lb + (1 - lb) * s;
            }
        } else if (name == "invert") {
            const float a = static_cast<float>(std::min(1.0, number()));
            for (int r = 0; r < 3; ++r) { f.m[r][r] = 1 - 2 * a; f.add[r] = a; }
        } else if (name == "opacity") {
            f.alpha = static_cast<float>(std::min(1.0, number()));
        } else if (name == "hue-rotate") {
            // Filter Effects 1 §8.1 hue-rotate: the angle in deg, grad, rad or
            // turn (a bare number reads as degrees); the matrix is the spec's,
            // built on the same luminance weights as saturate.
            double degrees = 0;
            if (!css_angle(arg, &degrees)) css_number(arg, &degrees);
            const double t = degrees * 3.14159265358979323846 / 180.0;
            const float c = static_cast<float>(std::cos(t)), sn = static_cast<float>(std::sin(t));
            f.m[0][0] = 0.213f + c * 0.787f - sn * 0.213f; f.m[0][1] = 0.715f - c * 0.715f - sn * 0.715f; f.m[0][2] = 0.072f - c * 0.072f + sn * 0.928f;
            f.m[1][0] = 0.213f - c * 0.213f + sn * 0.143f; f.m[1][1] = 0.715f + c * 0.285f + sn * 0.140f; f.m[1][2] = 0.072f - c * 0.072f - sn * 0.283f;
            f.m[2][0] = 0.213f - c * 0.213f - sn * 0.787f; f.m[2][1] = 0.715f - c * 0.715f + sn * 0.715f; f.m[2][2] = 0.072f + c * 0.928f + sn * 0.072f;
        } else if (name == "drop-shadow") {
            colour = false;
            // Like a box-shadow without spread; the box's border box stands in
            // for its alpha shape, which is right for a card and rough for text.
            Shadow sh;
            if (read_shadow(arg, ctx, font_size, resolve_color(style, "color"), &sh)) {
                if (drop_shadows) drop_shadows->push_back(sh);
                any = true;
            }
        } else {
            colour = false;   // blur() handled elsewhere; url() not applied
        }
        if (colour) {
            out->then(f);
            any = true;
        }
    }
    return any;
}

// Pushes a polygon clip onto the state's chain, mapping it through the
// transform in force so it lives in screen space (see ClipNode).
void push_clip(PaintState* state, std::vector<ClipPoint> polygon, BoxId overflow_owner = kNoBox,
               const Element* overflow_element = nullptr) {
    if (polygon.size() < 3) return;
    if (state->transformed) {
        for (ClipPoint& p : polygon) {
            double x = 0, y = 0;
            state->xform.apply(p.x, p.y, &x, &y);
            p.x = x;
            p.y = y;
        }
    }
    auto n = std::make_shared<ClipNode>();
    n->overflow_owner = overflow_owner;
    n->overflow_element = overflow_element;
    n->polygon = std::move(polygon);
    n->prepare();
    n->parent = state->clip;
    state->clip = std::move(n);
}

// ---- clip-path (CSS Masking L1 §5) --------------------------------------------
//
// polygon(), circle(), ellipse() and inset() against the border box; url()
// and the other reference boxes are not handled (no clip). Lengths resolve
// like any other; percentages against the box's width (x) or height (y),
// and for a circle's radius against sqrt(w^2 + h^2) / sqrt(2).


// Clears `valid` for anything but a length or percentage.
double clip_len(std::string_view raw, const LayoutContext& ctx, double font_size, double basis, bool* valid) {
    const ResolvedLength r = resolve_length(raw, ctx, font_size, basis);
    if (r.kind == LengthKind::Length) return r.pixels;
    if (r.kind == LengthKind::Percent) return basis * r.percent * 0.01;
    *valid = false;
    return 0;
}

std::string_view trim_view(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

// Splits at whitespace OUTSIDE parentheses. A component may be a function
// with spaces of its own -- `calc(100% - 2px)` is one coordinate, and cut at
// its spaces it became three, of which the caller read the first two.
std::vector<std::string_view> split_ws(std::string_view s) {
    std::vector<std::string_view> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        const size_t start = i;
        int depth = 0;
        while (i < s.size() && (depth > 0 || !std::isspace(static_cast<unsigned char>(s[i])))) {
            if (s[i] == '(') ++depth;
            else if (s[i] == ')' && depth > 0) --depth;
            ++i;
        }
        if (i > start) out.push_back(s.substr(start, i - start));
    }
    return out;
}

// A <position> component: keyword or length-percentage, against `basis`.
double position_component(std::string_view raw, const LayoutContext& ctx, double font_size,
                          double basis, bool* valid) {
    if (ci_equal(raw, "left") || ci_equal(raw, "top")) return 0;
    if (ci_equal(raw, "center")) return basis * 0.5;
    if (ci_equal(raw, "right") || ci_equal(raw, "bottom")) return basis;
    return clip_len(raw, ctx, font_size, basis, valid);
}

void ellipse_points(double cx, double cy, double rx, double ry, std::vector<ClipPoint>* out) {
    const int n = 48;
    for (int i = 0; i < n; ++i) {
        const double a = 2 * 3.14159265358979323846 * i / n;
        out->push_back({cx + rx * std::cos(a), cy + ry * std::sin(a)});
    }
}

// False when there is no clip, which is also what an invalid value means. True
// with fewer than three points is a shape without an area -- `circle(0)`, the
// start of a reveal -- and clips everything.
bool parse_clip_path(const ComputedStyle* style, const LayoutContext& ctx, double font_size,
                     const Rect& box, std::vector<ClipPoint>* out) {
    const std::string_view raw = trim_view(get(style, WEVA_PROP("clip-path")));
    if (raw.empty() || ci_equal(raw, "none")) return false;
    const size_t open = raw.find('(');
    const size_t close = raw.rfind(')');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open) return false;
    std::string name(trim_view(raw.substr(0, open)));
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const std::string_view inner = trim_view(raw.substr(open + 1, close - open - 1));
    out->clear();
    bool valid = true;

    if (name == "polygon") {
        size_t i = 0;
        bool first = true;
        while (i <= inner.size()) {
            size_t comma = inner.find(',', i);
            if (comma == std::string_view::npos) comma = inner.size();
            const std::string_view seg = trim_view(inner.substr(i, comma - i));
            i = comma + 1;
            if (seg.empty()) continue;
            if (first && (ci_equal(seg, "nonzero") || ci_equal(seg, "evenodd"))) { first = false; continue; }
            first = false;
            const std::vector<std::string_view> parts = split_ws(seg);
            if (parts.size() < 2) return false;
            out->push_back({box.x + clip_len(parts[0], ctx, font_size, box.width, &valid),
                            box.y + clip_len(parts[1], ctx, font_size, box.height, &valid)});
        }
        return valid && !out->empty();
    }

    // circle( [<radius>]? [at <position>]? ), ellipse( [rx ry]? [at ...]? )
    if (name == "circle" || name == "ellipse") {
        std::string_view shape = inner, pos;
        const size_t at = inner.find(" at ");
        if (at != std::string_view::npos) {
            shape = trim_view(inner.substr(0, at));
            pos = trim_view(inner.substr(at + 4));
        } else if (inner.substr(0, 3) == "at " || inner.substr(0, 3) == "at\t") {
            shape = {};
            pos = trim_view(inner.substr(3));
        }
        double cx = box.width * 0.5, cy = box.height * 0.5;
        if (!pos.empty()) {
            std::string px, py;
            split_position(pos, &px, &py);
            cx = position_component(px, ctx, font_size, box.width, &valid);
            cy = position_component(py, ctx, font_size, box.height, &valid);
        }
        // Distances to the box's sides from a centre that may lie outside it.
        const double left = std::fabs(cx), right = std::fabs(box.width - cx);
        const double top = std::fabs(cy), bottom = std::fabs(box.height - cy);
        // A negative radius is invalid; a calc() that comes out negative is 0.
        const auto radius = [&](std::string_view r, double basis) {
            const double v = clip_len(r, ctx, font_size, basis, &valid);
            if (v < 0 && r.find('(') == std::string_view::npos) valid = false;
            return std::max(0.0, v);
        };
        const auto side_radius = [&](std::string_view r, double along_basis, bool horizontal) {
            const double d0 = horizontal ? left : top, d1 = horizontal ? right : bottom;
            if (r.empty() || ci_equal(r, "closest-side")) return std::min(d0, d1);
            if (ci_equal(r, "farthest-side")) return std::max(d0, d1);
            return radius(r, along_basis);
        };
        double rx = 0, ry = 0;
        const std::vector<std::string_view> rs = split_ws(shape);
        if (name == "circle") {
            const double basis = std::sqrt(box.width * box.width + box.height * box.height) / std::sqrt(2.0);
            const std::string_view r = rs.empty() ? std::string_view() : rs[0];
            if (r.empty() || ci_equal(r, "closest-side")) {
                rx = ry = std::min({left, top, right, bottom});
            } else if (ci_equal(r, "farthest-side")) {
                rx = ry = std::max({left, top, right, bottom});
            } else {
                rx = ry = radius(r, basis);
            }
        } else {
            rx = side_radius(rs.empty() ? std::string_view() : rs[0], box.width, true);
            ry = side_radius(rs.size() > 1 ? rs[1] : std::string_view(), box.height, false);
        }
        if (rx > 0 && ry > 0) ellipse_points(box.x + cx, box.y + cy, rx, ry, out);
        return valid;
    }

    // inset( <top> [<right> [<bottom> [<left>]]] [round <radius>] )
    if (name == "inset") {
        std::string_view offsets = inner, round;
        const size_t r = inner.find(" round ");
        if (r != std::string_view::npos) {
            offsets = trim_view(inner.substr(0, r));
            round = trim_view(inner.substr(r + 7));
        }
        const std::vector<std::string_view> o = split_ws(offsets);
        if (o.empty()) return false;
        const double t = clip_len(o[0], ctx, font_size, box.height, &valid);
        const double rt = clip_len(o.size() > 1 ? o[1] : o[0], ctx, font_size, box.width, &valid);
        const double bt = clip_len(o.size() > 2 ? o[2] : o[0], ctx, font_size, box.height, &valid);
        const double lt = clip_len(o.size() > 3 ? o[3] : (o.size() > 1 ? o[1] : o[0]), ctx, font_size, box.width, &valid);
        const Rect inset(box.x + lt, box.y + t, box.width - lt - rt, box.height - t - bt);
        if (inset.width <= 0 || inset.height <= 0) return valid;
        BorderRadii radii;
        if (!round.empty()) {
            const std::vector<std::string_view> rr = split_ws(round);
            const auto cr = [&](size_t i) {
                const std::string_view v = rr[std::min(i, rr.size() - 1)];
                return CornerRadius(clip_len(v, ctx, font_size, inset.width, &valid),
                                    clip_len(v, ctx, font_size, inset.height, &valid));
            };
            radii = BorderRadii(cr(0), cr(1), cr(2), cr(3));
        }
        *out = rounded_rect_outline(inset, radii);
        return valid;
    }
    return false;
}

Recti intersect(const Recti& a, const Recti& b) {
    const int x0 = std::max(a.x, b.x), y0 = std::max(a.y, b.y);
    const int x1 = std::min(a.x + a.width, b.x + b.width);
    const int y1 = std::min(a.y + a.height, b.y + b.height);
    return {x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
}

// Packs every glyph the document will draw, without emitting any geometry.
//
// This exists so the atlas is uploaded exactly once per frame. Uploading it
// lazily at the first text draw looks equivalent and is not: a later run that
// adds a glyph makes the atlas dirty again, and the upload releases the texture
// the earlier draw already referenced. The published draw list then names a
// texture that no longer exists, which a host that maps ids faithfully renders
// untextured — and which, under a real GPU backend, frees a texture a queued
// draw is still using. Shaping twice is cheap next to that.
// Use the same registered family for layout and paint. A metrics-only family
// or a face from another backend keeps the document's rendering fallback.
FaceHandle family_face(const ComputedStyle* style, const LayoutContext& ctx,
                       const PaintContext& paint) {
    if (ctx.fonts.empty()) return paint.face;
    const auto* metrics = ctx.font_for(get(style, WEVA_PROP("font-family")));
    const auto face = metrics ? metrics->rendering_face(paint.font) : FaceHandle{};
    return face.id ? face : paint.face;
}
FaceHandle face_for_run(const Box& b, const LayoutContext& ctx, const PaintContext& paint) {
    const auto face = family_face(b.style, ctx, paint);
    if (!paint.font) return face;
    const int weight = resolve_font_weight(b.style);
    const bool italic = resolve_font_italic(b.style);
    if (weight < 600 && !italic) return face;
    return paint.font->variant(face, weight, italic);
}

// A thick line as one quad: the segment's direction, its normal, and the four
// corners half a thickness either side. The engine tessellates rectangles and
// rounded rectangles and nothing else, and a checkmark is two strokes at an
// angle.
void stroke_segment(const Vec2& from, const Vec2& to, double thickness,
                    const LinearColor& color, Mesh* out) {
    const double dx = to.x - from.x, dy = to.y - from.y;
    const double length = std::sqrt(dx * dx + dy * dy);
    if (length <= 0 || thickness <= 0) return;
    const double nx = -dy / length * thickness * 0.5;
    const double ny = dx / length * thickness * 0.5;
    // Extended half a thickness at each end, so the two strokes of a tick meet
    // in a filled corner rather than a notch.
    const double ex = dx / length * thickness * 0.5;
    const double ey = dy / length * thickness * 0.5;
    const uint32_t base = static_cast<uint32_t>(out->vertices.size());
    const auto at = [](double px, double py) {
        return Vec2{static_cast<float>(px), static_cast<float>(py)};
    };
    const Vec2 corners[4] = {at(from.x + nx - ex, from.y + ny - ey),
                             at(to.x + nx + ex, to.y + ny + ey),
                             at(to.x - nx + ex, to.y - ny + ey),
                             at(from.x - nx - ex, from.y - ny - ey)};
    for (const Vec2& p : corners) out->vertices.push_back(Vertex{p, color, {0, 0}});
    for (uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u}) out->indices.push_back(base + i);
}

// White on a dark accent, near-black on a light one -- so a tick stays visible
// whatever `accent-color` the page chose.
LinearColor tick_color_on(const LinearColor& accent) {
    const double luminance = 0.2126 * accent.r + 0.7152 * accent.g + 0.0722 * accent.b;
    return luminance > 0.35 ? LinearColor::from_srgb(20, 22, 26, 1.0f)
                            : LinearColor::from_srgb(255, 255, 255, 1.0f);
}

// ---- Form controls (Runtime/Forms/InputRenderer.cs) -----------------------
//
// An <input>'s value, a <select>'s chosen option and a placeholder are not in
// the box tree — the runtime paints them as an overlay on the control's box,
// and so does this. Checkbox / radio marks, the range rail + thumb and the
// select chevron are the same UA drawings the reference emits.

bool ci_equal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string input_type(const Element& e) {
    return std::string(form_input_type(e));
}

// Selectedness is shared by painting, selectors and the control API.
const Element* selected_option(const Element& select) {
    for (const auto* option : form_options(select)) if (option->form_selected()) return option;
    return nullptr;
}

struct ControlText {
    std::string text;
    std::string_view source;
    std::vector<size_t> source_boundaries;
    bool password = false;
    bool placeholder = false;   // painted faded
    bool centered = true;       // vertically, in the content box (single-line controls)

    size_t display_offset(size_t offset) const {
        if (!password) return std::min(offset, text.size());
        const auto at = std::upper_bound(source_boundaries.begin(), source_boundaries.end(), offset);
        return static_cast<size_t>(at - source_boundaries.begin() - 1) * 3; // U+2022 is three UTF-8 bytes.
    }
    size_t source_offset(size_t offset) const {
        if (!password) return std::min(offset, text.size());
        return source_boundaries[std::min(offset / 3, source_boundaries.size() - 1)];
    }
};

// Carets and selection edges follow advances, including spaces and glyphs
// without bitmaps. Ink bounds exclude those advances and can overhang them.
double text_advance(std::string_view text, double fs, const PaintContext& paint,
                    const FaceHandle& face, double spacing) {
    if (!paint.font || text.empty()) return 0;
    std::vector<ShapedGlyph> glyphs;
    paint.font->shape(face, text, fs, &glyphs);
    double advance = 0;
    for (const ShapedGlyph& glyph : glyphs) advance += glyph.x_advance + spacing;
    return advance;
}

// The text a control shows that no box carries. False for controls whose
// content is in the tree (a <textarea> with text, a <button>) or drawn as a
// mark rather than text.
bool form_control_text(const Box& b, ControlText* out) {
    if (!b.element || b.kind != BoxKind::Block) return false;
    const Element& e = *b.element;
    const std::string_view tag = e.tag_name();
    if (tag == "input") {
        const std::string type = input_type(e);
        if (type == "checkbox" || type == "radio" || type == "range" || type == "hidden" ||
            type == "file" || type == "color" || type == "image") {
            return false;
        }
        const std::string_view value = e.form_edit_value();
        out->source = value;
        if (type == "submit" || type == "button" || type == "reset") {
            out->text = !value.empty() ? std::string(value)
                        : type == "submit" ? "Submit" : type == "reset" ? "Reset" : "";
            return !out->text.empty();
        }
        if (!value.empty()) {
            if (type == "password") {
                out->password = true;
                out->text.clear();
                out->source_boundaries = {0};
                Graphemes clusters(value);
                size_t end = 0;
                while (clusters.next(&end)) {
                    out->source_boundaries.push_back(end);
                    out->text += "\xE2\x80\xA2";
                }
            } else {
                out->text = std::string(value);
            }
            return true;
        }
        const std::string_view ph = e.get_attribute("placeholder");
        if (ph.empty()) return true; // Empty editable fields still paint their caret.
        out->text = std::string(ph);
        out->placeholder = true;
        return true;
    }
    if (tag == "select") {
        if (select_is_listbox(e)) return false;
        const Element* opt = selected_option(e);
        if (!opt) return false;
        out->text = option_label(*opt);
        return !out->text.empty();
    }
    if (tag == "textarea") {
        out->centered = false;
        if (!e.form_edit_value().empty()) return false;
        const std::string_view ph = e.get_attribute("placeholder");
        if (ph.empty()) return false;
        out->text = std::string(ph);
        out->placeholder = true;
        return true;
    }
    return false;
}

bool is_form_control(const Box& b) {
    if (!b.element || b.kind != BoxKind::Block) return false;
    const std::string_view tag = b.element->tag_name();
    return tag == "input" || tag == "select" || tag == "textarea";
}

double control_text_offset(const Box& b, bool centered, double content_height, const FontMetrics& metrics, double fs) {
    if (!centered) return 0;
    const double offset = metrics.leading_above(content_height, fs);
    // Short text fields keep their line centered; buttons and selects retain
    // their non-negative content offset.
    return b.element && form_is_text_entry(*b.element) ? offset : std::max(0.0, offset);
}

// ---- text decorations (CSS Text Decoration L4) ---------------------------
//
// The UA stylesheet has asked for `text-decoration: underline` on <a> and <u>
// since the beginning and nothing drew it, so every link in every document was
// plain. This is the fourth UA rule this audit has found styling something the
// port never created.

enum DecorationFlags {
    kNoDecoration = 0,
    kUnderline = 1 << 0,
    kOverline = 1 << 1,
    kLineThrough = 1 << 2,
};

int decoration_flags_of(const ComputedStyle* style) {
    if (!style) return kNoDecoration;
    // The longhand first; the shorthand's other components (style, colour,
    // thickness) are read separately, and either may carry the line.
    std::string_view raw = get(style, WEVA_PROP("text-decoration-line"));
    if (raw.empty() || raw == "none") raw = get(style, WEVA_PROP("text-decoration"));
    if (raw.empty() || raw == "none") return kNoDecoration;
    int flags = kNoDecoration;
    if (raw.find("underline") != std::string_view::npos) flags |= kUnderline;
    if (raw.find("overline") != std::string_view::npos) flags |= kOverline;
    if (raw.find("line-through") != std::string_view::npos) flags |= kLineThrough;
    return flags;
}

bool takes_decoration(const Box& b) {
    return !b.is_inline_block && b.display != DisplayKind::InlineFlex && b.display != DisplayKind::InlineGrid &&
           b.display != DisplayKind::InlineTable && b.position != PositionType::Absolute &&
           b.position != PositionType::Fixed && !b.is_float();
}

// Calls `emit(offset, extent)` for each dash of a line `length` long, a dash
// and a gap of the same size in turn, leaving out those outside `visible_from`
// .. `visible_to`. The page chooses the length and the dash freely, so a line
// that would still take more dashes than any screen shows is drawn solid.
template <typename Emit>
void for_each_dash(double length, double dash, double visible_from, double visible_to, Emit&& emit) {
    constexpr double kMaxDashes = 8192;
    const double from = std::max(0.0, visible_from), to = std::min(length, visible_to);
    if (!(to > from)) return;
    const double period = dash * 2;
    const double first = std::floor(from / period), last = std::ceil(to / period);
    if (!(last - first <= kMaxDashes)) {
        emit(from, to - from);
        return;
    }
    const int count = static_cast<int>(last - first);
    for (int i = 0; i < count; ++i) {
        const double at = (first + i) * period;
        if (at < length) emit(at, std::min(dash, length - at));
    }
}

// The part of an axis the scissor leaves visible, from `origin`; all of it
// when there is no scissor, or a transform between the two.
struct VisibleSpan {
    double from = -std::numeric_limits<double>::infinity(), to = std::numeric_limits<double>::infinity();
};
VisibleSpan visible_span(const Recti* scissor, bool horizontal, double origin) {
    VisibleSpan span;
    if (!scissor) return span;
    span.from = (horizontal ? scissor->x : scissor->y) - origin;
    span.to = span.from + (horizontal ? scissor->width : scissor->height);
    return span;
}

// Solid, and everything else drawn as solid for now: a dashed or wavy rule is
// a pattern of rects, and getting the line there at all is the difference
// between a link that looks like one and a link that does not.
void paint_text_decorations(int flags, double x, double baseline, double width, double ascent,
                            double font_size, const ComputedStyle* style,
                            const LayoutContext& ctx, const LinearColor& text_color,
                            const PaintContext& paint, double opacity,
                            const Transform2D* xf, const Recti* scissor, const ClipNode* clip,
                            const ColorFilter* filter) {
    if (flags == kNoDecoration || width <= 0) return;
    // CSS Text Decoration L4 3.2: `auto` is the font's own, and this is the
    // reference's fallback for a face that does not say.
    double thickness = std::max(1.0, ascent / 12.0);
    const std::string_view declared = get(style, WEVA_PROP("text-decoration-thickness"));
    if (!declared.empty() && declared != "auto" && declared != "from-font") {
        const ResolvedLength r = resolve_length(declared, ctx, font_size, font_size);
        if (r.kind == LengthKind::Length && r.pixels > 0) thickness = r.pixels;
    }
    LinearColor color = text_color;
    const std::string_view decl_color = get(style, WEVA_PROP("text-decoration-color"));
    if (!decl_color.empty() && decl_color != "currentcolor" && decl_color != "currentColor") {
        color = resolve_color(style, "text-decoration-color");
    }
    double extra = 0;
    const std::string_view offset = get(style, WEVA_PROP("text-underline-offset"));
    if (!offset.empty() && offset != "auto") {
        const ResolvedLength r = resolve_length(offset, ctx, font_size, font_size);
        if (r.kind == LengthKind::Length) extra = std::max(0.0, r.pixels);
    }

    // `text-decoration-style`. The shapes are the reference's, so a rule set
    // by one engine and drawn by the other has the same dashes in the same
    // places -- and `wavy` is drawn as dashed by both, since a sine needs a
    // curve primitive neither renderer has.
    const std::string_view deco_style = get(style, WEVA_PROP("text-decoration-style"));
    Mesh mesh;
    const auto segment = [&](double sx, double sy, double sw) {
        if (sw > 0) tessellate_rect(Rect(sx, sy, sw, thickness), color, &mesh, false);
    };
    const auto line = [&](double y) {
        if (deco_style == "double") {
            // Two parallel rules, a gap of one and a half thicknesses apart.
            segment(x, y, width);
            segment(x, y + thickness * 1.5, width);
            return;
        }
        if (deco_style == "dotted" || deco_style == "dashed" || deco_style == "wavy") {
            // Dots are one thickness with a gap of one; dashes are three with
            // a gap of three. The last one is cut to the run rather than
            // overrunning it.
            const double dot = deco_style == "dotted" ? std::max(1.0, thickness)
                                                      : std::max(2.0, thickness * 3.0);
            const VisibleSpan span = visible_span(xf ? nullptr : scissor, true, x);
            for_each_dash(width, dot, span.from, span.to,
                          [&](double at, double extent) { segment(x + at, y, extent); });
            return;
        }
        segment(x, y, width);
    };
    // The same three positions the reference uses, so a document set by one
    // engine and rendered by the other has its rules in the same places.
    if (flags & kUnderline) line(baseline + ascent / 8.0 + extra);
    if (flags & kOverline) line(baseline - ascent);
    if (flags & kLineThrough) line(baseline - ascent * 0.4);
    draw_mesh(std::move(mesh), paint.backend, {}, opacity, xf, clip, filter);
}

const FontMetrics* control_metrics(const LayoutContext& ctx, const ComputedStyle* style) {
    const FontMetrics* base = ctx.font_for(get(style, WEVA_PROP("font-family")));
    if (!ctx.variant_metrics || !base) return base;
    const int weight = resolve_font_weight(style);
    const bool italic = resolve_font_italic(style);
    if (weight < 600 && !italic) return base;
    const FontMetrics* v = ctx.variant_metrics(ctx.variant_user, base, weight, italic);
    return v ? v : base;
}

// The lines through one run: its own element's, those of the inline elements
// around it on the line, and those of the blocks around that, outermost first.
// Each takes its colour, thickness and place from the element that asks for it.
void paint_run_decorations(const BoxTree& tree, const Box& run, double x, double baseline, bool struck,
                           const LayoutContext& ctx, const PaintState& state, const PaintContext& paint, const Transform2D* xf) {
    const bool on_line = run.parent != kNoBox && tree[run.parent].kind == BoxKind::Line;
    const ComputedStyle* const block = on_line ? tree[run.parent].style : nullptr;
    std::vector<const ComputedStyle*> from;
    const auto add = [&](const ComputedStyle* s) {
        const int flags = decoration_flags_of(s);
        if (struck ? flags & kLineThrough : flags & ~kLineThrough) from.push_back(s);
    };
    if (on_line) for (const ComputedStyle* s = run.style; s && s != block; s = s->inherit_parent()) add(s);
    for (const DecoratingBlock* d = state.decorated_by.get(); d; d = d->parent.get()) add(d->style);
    for (auto it = from.rbegin(); it != from.rend(); ++it) {
        const double font_size = font_size_px(*it, nullptr, ctx);
        const FontMetrics* metrics = control_metrics(ctx, *it);
        const int flags = decoration_flags_of(*it);
        paint_text_decorations(struck ? flags & kLineThrough : flags & ~kLineThrough, x, baseline, run.width,
                               metrics ? metrics->ascent(font_size) : font_size * 0.8, font_size, *it, ctx,
                               resolve_color(*it, "color"), paint, state.opacity, xf,
                               state.scissor ? &*state.scissor : nullptr, state.clip.get(), state.filter.get());
    }
}

// CSS UI 4 §5.5 accent-color; `auto` is the platform default, the runtime's
// indigo.
LinearColor accent_color_of(const ComputedStyle* style) {
    const LinearColor kCheck(0.090f, 0.196f, 0.671f, 1.f);
    const std::string_view raw = get(style, WEVA_PROP("accent-color"));
    if (raw.empty() || ci_equal(raw, "auto")) return kCheck;
    const LinearColor c = resolve_color(style, "accent-color");
    return c.a > 0 ? c : kCheck;
}

// A paint-time pseudo-element style (::placeholder, ::selection) of a text
// field, or null when no author rule targets it on that host.
const ComputedStyle* pseudo_style_of(const PaintContext& paint, const Element* host,
                                     std::string_view name) {
    if (!paint.styles || !host) return nullptr;
    return paint.styles->pseudo_style_of(*host, name);
}

// The ::selection band: the pseudo's own `background-color` when an author
// gave one that is not transparent, else the UA's blue at an alpha that
// leaves the glyphs readable (the band goes BEHIND them).
LinearColor selection_band_color(const PaintContext& paint, const Element* host) {
    const LinearColor ua = LinearColor::from_srgb(51, 144, 255, 0.45f);
    const ComputedStyle* ps = pseudo_style_of(paint, host, "selection");
    if (!ps || !ps->contains_own("background-color")) return ua;
    const std::string_view raw = ps->get(WEVA_PROP("background-color"));
    if (raw.empty() || ci_equal(raw, "transparent")) return ua;
    const LinearColor c = resolve_color(ps, "background-color");
    return c.a > 0 ? c : ua;
}

// The placeholder's colour: the ::placeholder rule's own `color` (with its
// `opacity`, as Chrome's UA sheet fades it that way), else the host's text
// colour at half strength.
LinearColor placeholder_color(const PaintContext& paint, const Element* host,
                              const LinearColor& host_color) {
    const ComputedStyle* ps = pseudo_style_of(paint, host, "placeholder");
    if (!ps) return LinearColor(host_color.r * 0.5f, host_color.g * 0.5f, host_color.b * 0.5f, host_color.a * 0.5f);
    LinearColor c = host_color;
    bool styled = false;
    if (ps->contains_own("color")) {
        const std::string_view raw = ps->get(WEVA_PROP("color"));
        if (!raw.empty() && !ci_equal(raw, "currentcolor")) { c = resolve_color(ps, "color"); styled = true; }
        else styled = true;   // currentcolor: the host's colour, at full strength
    }
    if (ps->contains_own("opacity")) {
        c.a *= static_cast<float>(resolve_opacity(ps));
        styled = true;
    }
    if (!styled) return LinearColor(host_color.r * 0.5f, host_color.g * 0.5f, host_color.b * 0.5f, host_color.a * 0.5f);
    return c;
}

} // namespace

// CSS Compositing 1 §11 <blend-mode> keywords, shared by mix-blend-mode here
// and background-blend-mode in the rasterizer. Defined in this translation
// unit rather than background.cpp because a test includes that file whole.
BlendMode blend_mode_from_keyword(std::string_view raw) {
    static const char* kNames[] = {"normal", "multiply", "screen", "overlay", "darken", "lighten",
                                   "color-dodge", "color-burn", "hard-light", "soft-light",
                                   "difference", "exclusion", "hue", "saturation", "color", "luminosity"};
    const std::string_view t = trim_view(raw);
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); ++i) {
        if (ci_equal(t, kNames[i])) return static_cast<BlendMode>(i);
    }
    return BlendMode::Normal;
}

namespace {

// CSS Compositing 1 §6.1 `mix-blend-mode`: the shared keyword table.
BlendMode blend_mode_of(std::string_view raw) { return blend_mode_from_keyword(raw); }

// CSS UI 4 §5.4 caret-color; `auto` is currentcolor, as Chrome draws it (the
// contrast adjustment the spec permits is not done). `transparent` is a
// legitimate value -- a page that draws its own cursor hides the UA's.
LinearColor caret_color_of(const ComputedStyle* style) {
    const std::string_view raw = get(style, WEVA_PROP("caret-color"));
    if (raw.empty() || ci_equal(raw, "auto") || ci_equal(raw, "currentcolor")) {
        return resolve_color(style, "color");
    }
    return resolve_color(style, "caret-color");
}

void fill_rounded(const Rect& r, double radius, const LinearColor& color, RenderInterface* backend,
                  double opacity, const Transform2D* xf, const ClipNode* clip = nullptr,
                  const ColorFilter* filter = nullptr) {
    if (r.width <= 0 || r.height <= 0 || !backend) return;
    Mesh mesh;
    const double rr = std::min(radius, std::min(r.width, r.height) * 0.5);
    const CornerRadius cr(rr);
    tessellate_rounded_rect(r, BorderRadii(cr, cr, cr, cr), color, &mesh);
    draw_mesh(std::move(mesh), backend, {}, opacity, xf, clip, filter);
}

// Draws a run's glyphs. A filter works on the vertex colour of coverage
// glyphs, but a colour glyph's colours are texels in the atlas every run
// shares, so under a filter it is drawn from a filtered copy.
void draw_glyphs(Mesh&& text, const std::vector<uint32_t>& color_quads, const PaintContext& paint,
                 TextureHandle atlas_texture, const PaintState& state, const Transform2D* xf,
                 const ClipNode* clip) {
    const ColorFilter* filter = state.filter.get();
    if (filter) {
        const int aw = paint.atlas->width(), ah = paint.atlas->height();
        for (size_t i = color_quads.size(); i-- > 0;) {
            const Vertex* corner = &text.vertices[size_t{color_quads[i]} * 4];
            const int x = static_cast<int>(std::lround(corner[0].tex_coord.x * aw));
            const int y = static_cast<int>(std::lround(corner[0].tex_coord.y * ah));
            const int w = static_cast<int>(std::lround(corner[2].tex_coord.x * aw)) - x;
            const int h = static_cast<int>(std::lround(corner[2].tex_coord.y * ah)) - y;
            std::string key("glyph|");
            for (const int v : {x, y, w, h}) append_texture_input(key, v);
            append_texture_input(key, paint.atlas->slot_version());
            append_filter_input(key, filter);
            TextureHandle tex;
            if (paint.texture_cache) tex = paint.texture_cache->get(key);
            if (!tex) {
                const uint8_t* atlas = paint.atlas->pixels().data();
                std::vector<uint8_t> rgba;
                for (int row = y; row < y + h; ++row) {
                    const uint8_t* start = atlas + (static_cast<size_t>(row) * aw + x) * 4;
                    rgba.insert(rgba.end(), start, start + static_cast<size_t>(w) * 4);
                }
                filter_rgba(&rgba, *filter);
                tex = paint.backend->generate_texture(rgba, {w, h});
                if (paint.texture_cache) paint.texture_cache->put(key, tex);
                else if (paint.owned_textures) paint.owned_textures->push_back(tex);
            }
            Mesh glyph;
            glyph.vertices.assign(corner, corner + 4);
            glyph.indices = {0, 1, 2, 0, 2, 3};
            for (int k = 0; k < 4; ++k) {
                glyph.vertices[k].tex_coord = {k == 1 || k == 2 ? 1.f : 0.f, k >= 2 ? 1.f : 0.f};
            }
            const auto quad = text.indices.begin() + static_cast<std::ptrdiff_t>(color_quads[i]) * 6;
            text.indices.erase(quad, quad + 6);
            draw_mesh(std::move(glyph), paint.backend, tex, state.opacity, xf, clip);
        }
    }
    if (text.indices.empty()) return;
    draw_mesh(std::move(text), paint.backend, atlas_texture, state.opacity, xf, clip, filter);
}

void paint_form_control(const Box& b, const LayoutContext& ctx, double x, double y, double fs,
                        const PaintContext& paint, TextureHandle atlas_texture,
                        const PaintState& state, const Transform2D* xf) {
    const Element& e = *b.element;
    const std::string_view tag = e.tag_name();
    const bool skip_contents = b.style && b.style->get(WEVA_PROP("content-visibility")) == "hidden";
    const double cl = x + b.border_left + b.padding_left;
    const double ct = y + b.border_top + b.padding_top;
    const double cw = b.width - b.border_left - b.border_right - b.padding_left - b.padding_right;
    const double ch = b.height - b.border_top - b.border_bottom - b.padding_top - b.padding_bottom;
    if (tag == "input") {
        const std::string type = input_type(e);
        if (type == "checkbox") {
            if (!e.form_checked()) return;
            // Chrome fills the whole box with the accent colour and puts a
            // white tick on it. An accent-coloured square with nothing in it
            // reads as "some state", not as "checked" -- at 13px there is
            // nothing to tell it from an unchecked box that happens to be
            // filled, which is what this looked like before.
            const LinearColor accent = accent_color_of(b.style);
            fill_rounded(Rect(x, y, b.width, b.height), 2, accent, paint.backend, state.opacity,
                         xf, state.clip.get(), state.filter.get());
            const double w = b.width, h = b.height;
            const double thickness = std::max(1.5, w * 0.12);
            // Two strokes, in the proportions a checkmark is drawn in: down to
            // the low point, then up and out past it.
            const auto point = [](double px, double py) {
                return Vec2{static_cast<float>(px), static_cast<float>(py)};
            };
            const Vec2 a = point(x + w * 0.24, y + h * 0.52);
            const Vec2 mid = point(x + w * 0.42, y + h * 0.70);
            const Vec2 c = point(x + w * 0.76, y + h * 0.30);
            Mesh tick;
            const LinearColor ink = tick_color_on(accent);
            stroke_segment(a, mid, thickness, ink, &tick);
            stroke_segment(mid, c, thickness, ink, &tick);
            draw_mesh(std::move(tick), paint.backend, {}, state.opacity, xf, state.clip.get(),
                      state.filter.get());
            return;
        }
        if (type == "radio") {
            if (!e.form_checked()) return;
            const double inset = b.width * 0.25;
            const double d = b.width - 2 * inset;
            fill_rounded(Rect(x + inset, y + inset, d, d), d * 0.5, accent_color_of(b.style),
                         paint.backend, state.opacity, xf, state.clip.get(), state.filter.get());
            return;
        }
        if (type == "range") {
            const RangeValue range(e);
            double frac = range.max > range.min ? (range.value - range.min) / (range.max - range.min) : 0;
            if (!(frac >= 0)) frac = 0;
            if (frac > 1) frac = 1;
            const RangeTrack track(b, x, y);
            if (track.length <= 0 || track.cross <= 0) return;
            if (track.reversed) frac = 1 - frac;
            const LinearColor accent = accent_color_of(b.style);
            const double thumb = track.thumb;
            const double centre = thumb * .5 + frac * track.travel;
            const double cx = track.vertical ? cl + track.cross * .5 : cl + centre;
            const double cy = track.vertical ? ct + centre : ct + track.cross * .5;
            const auto rail_rect = [&](double start, double length) {
                return track.vertical
                    ? Rect(cl + (track.cross - track.rail) * .5, ct + start, track.rail, length)
                    : Rect(cl + start, ct + (track.cross - track.rail) * .5, length, track.rail);
            };
            LinearColor groove = accent;
            groove.a *= 0.3f;
            fill_rounded(rail_rect(0, track.length), track.rail * 0.5, groove, paint.backend,
                         state.opacity, xf, state.clip.get(), state.filter.get());
            const double fill_start = track.reversed ? centre : 0;
            const double fill_length = track.reversed ? track.length - centre : centre;
            if (fill_length > 0) {
                fill_rounded(rail_rect(fill_start, fill_length), track.rail * 0.5, accent, paint.backend,
                             state.opacity, xf, state.clip.get(), state.filter.get());
            }
            if (!skip_contents)
                fill_rounded(Rect(cx - thumb * 0.5, cy - thumb * 0.5, thumb, thumb), thumb * 0.5, accent,
                             paint.backend, state.opacity, xf, state.clip.get(), state.filter.get());
            return;
        }
    }

    ControlText t;
    const bool has_text = !skip_contents && form_control_text(b, &t);
    if (has_text && paint.font && paint.atlas && cw > 0 && ch > 0) {
        const FaceHandle face = face_for_run(b, ctx, paint);
        FontInterfaceMetrics default_metrics(paint.font, face);
        const FontMetrics* m = control_metrics(ctx, b.style);
        if (!m) m = &default_metrics;
        const double ascent = m->ascent(fs);
        const double line_h = m->line_height(fs);
        const double text_top = ct + control_text_offset(b, t.centered, ch, *m, fs);
        const double baseline = text_top + ascent;
        LinearColor color = resolve_color(b.style, "color");
        if (t.placeholder) color = placeholder_color(paint, &e, color);
        // Clip the overlay to its content box. A transformed input needs
        // the transformed polygon, including its caret and selection.
        PaintState text_state = state;
        if (xf) push_clip(&text_state, {{cl, ct}, {cl + cw, ct}, {cl + cw, ct + ch}, {cl, ct + ch}});
        const ClipNode* text_clip = text_state.clip.get();
        Recti clip{static_cast<int>(std::floor(cl)), static_cast<int>(std::floor(ct)),
                   static_cast<int>(std::ceil(cl + cw)) - static_cast<int>(std::floor(cl)),
                   static_cast<int>(std::ceil(ct + ch)) - static_cast<int>(std::floor(ct))};
        if (xf) {
            clip = {static_cast<int>(std::floor(text_clip->min_x)), static_cast<int>(std::floor(text_clip->min_y)),
                    static_cast<int>(std::ceil(text_clip->max_x)) - static_cast<int>(std::floor(text_clip->min_x)),
                    static_cast<int>(std::ceil(text_clip->max_y)) - static_cast<int>(std::floor(text_clip->min_y))};
        }
        if (state.scissor) clip = intersect(*state.scissor, clip);
        paint.backend->set_scissor(&clip);
        // The selection band, behind the glyphs. An <input> draws its own text,
        // so the range indexes it directly -- there are no runs to map through.
        const double spacing = letter_spacing_of(b.style, ctx, fs);
        const double text_left = cl - (paint.caret.element == &e && !t.placeholder ? paint.caret.text_scroll_x : 0);
        const auto advance_to = [&](size_t offset) {
            return text_advance(std::string_view(t.text).substr(0, t.display_offset(offset)), fs, paint, face, spacing);
        };
        if (!t.placeholder && paint.caret.element == &e &&
            paint.caret.selection_to > paint.caret.selection_from) {
            const size_t from = paint.caret.selection_from;
            const size_t to = paint.caret.selection_to;
            if (to > from) {
                const double start = advance_to(from), end = advance_to(to);
                if (end > start) {
                    Mesh band;
                    tessellate_rect(Rect(text_left + start, text_top, end - start, line_h),
                                    selection_band_color(paint, &e), &band, false);
                    draw_mesh(std::move(band), paint.backend, {}, state.opacity, xf, text_clip,
                              state.filter.get());
                }
            }
        }
        Mesh text;
        std::vector<uint32_t> color_quads;
        build_text_geometry(t.text, text_left, baseline, fs, color, paint, &text, spacing, &face, xf, &color_quads);
        const int deco = decoration_flags_of(b.style);
        double run_w = 0;
        if (deco) {
            for (const Vertex& v : text.vertices)
                run_w = std::max<double>(run_w, v.position.x - text_left);
        }
        const auto rules = [&](int flags) {
            paint_text_decorations(flags, text_left, baseline, run_w, ascent, fs, b.style, ctx, color, paint,
                                   state.opacity, xf, &clip, text_clip, state.filter.get());
        };
        rules(deco & ~kLineThrough);
        draw_glyphs(std::move(text), color_quads, paint, atlas_texture, state, xf, text_clip);
        if (!t.placeholder && paint.caret.element == &e &&
            paint.caret.composition_to > paint.caret.composition_from) {
            const double from = advance_to(paint.caret.composition_from);
            const double to = advance_to(paint.caret.composition_to);
            Mesh underline;
            tessellate_rect(Rect(text_left + from, text_top + line_h - 1, to - from, 1),
                            color, &underline, false);
            draw_mesh(std::move(underline), paint.backend, {}, state.opacity, xf, text_clip, state.filter.get());
        }
        rules(deco & kLineThrough);

        // The caret, at the character the cursor sits before. Its x is the
        // width of the text up to that point, measured the same way the run
        // was laid out -- anything else and the bar drifts from the glyphs as
        // the value grows.
        if (paint.caret.visible && paint.caret.element == &e) {
            const double advance = t.placeholder ? 0 : advance_to(static_cast<size_t>(std::max(0, paint.caret.index)));
            // An empty prefix measures nothing, which is the left edge.
            const double caret_x = text_left + advance;
            Mesh bar;
            tessellate_rect(Rect(caret_x, text_top, 1.0, line_h), caret_color_of(b.style), &bar, false);
            draw_mesh(std::move(bar), paint.backend, {}, state.opacity, xf, text_clip,
                      state.filter.get());
        }
        paint.backend->set_scissor(state.scissor ? &*state.scissor : nullptr);
    }
    if (tag == "select" && !select_is_listbox(e)) {
        // The mark that says a list drops out of this: a triangle pointing
        // down, as every platform draws it. A grey dash -- which is what the
        // runtime's v1 drew and this inherited -- says nothing at all, and now
        // that the list really does open, the control should look like it.
        //
        // It takes the control's own text colour at three-quarter weight, so a
        // dark select gets a light arrow rather than a grey smudge.
        const double margin = 9, w = 9, h = 5;
        const double ax = x + b.width - margin - w, ay = y + (b.height - h) * 0.5;
        LinearColor ink = resolve_color(b.style, "color");
        if (ink.a <= 0) ink = LinearColor(0.6f, 0.6f, 0.6f, 1.f);
        ink.a *= 0.75f;
        const auto point = [](double px, double py) {
            return Vec2{static_cast<float>(px), static_cast<float>(py)};
        };
        Mesh arrow;
        arrow.vertices.push_back(Vertex{point(ax, ay), ink, {0, 0}});
        arrow.vertices.push_back(Vertex{point(ax + w, ay), ink, {0, 0}});
        arrow.vertices.push_back(Vertex{point(ax + w * 0.5, ay + h), ink, {0, 0}});
        arrow.indices = {0, 1, 2};
        draw_mesh(std::move(arrow), paint.backend, {}, state.opacity, xf, state.clip.get(),
                  state.filter.get());
    }
}

// Axis-aligned uniform scales can draw one atlas texel per screen pixel.
// Other transforms retain their normal geometry/filtering; do not distort
// glyph proportions or snap a rotated/skewed run to an unrelated grid.
//
// While the transform is being animated the scale is a new number every
// frame, and an exact raster would rasterize every glyph of the text again
// each frame at a size never asked for twice -- a card popping in with a
// `scale` keyframe spent 1-2 ms a frame in the font rasterizer and filled the
// atlas. So an animated scale snaps to eighth-octave rungs (about 9% apart):
// a pop-in crosses a handful of rungs, each rasterized once, and the quads
// stretch the nearest rung to the exact size. At rest the flag is clear and
// the text is exact again.
double text_raster_scale(const Transform2D* xf) {
    if (!xf || std::abs(xf->b) > 1e-6 || std::abs(xf->c) > 1e-6 ||
        std::abs(std::abs(xf->a) - std::abs(xf->d)) > 1e-6) return 1;
    double scale = std::abs(xf->a);
    if (!std::isfinite(scale) || scale < 1.0 / 16 || scale > 16) return 1;
    if (xf->animated) scale = std::exp2(std::round(std::log2(scale) * 8) / 8);
    return scale;
}

// Above this a quarter of a pixel is lost beside the gaps between letters, and
// four bitmaps of each glyph would crowd the atlas.
constexpr double kSubpixelTextMax = 48;

// How far into its line a run begins.
double line_offset_of(const BoxTree& tree, const Box& run) {
    return run.parent != kNoBox && tree[run.parent].kind == BoxKind::Line && !run.vertical_text ? run.x : 0;
}

// Walks a run's glyphs along the raster grid, in raster pixels from the start
// of their line. The line itself starts on a whole pixel wherever it is drawn,
// so the bitmaps it needs follow from its layout alone: the prepass, which does
// not know where anything lands, asks for the same ones as paint, and text that
// moves keeps them. A word is a run, so counting from the run instead would
// leave the gaps between words uneven.
//
// The prepass and paint both walk with this. Adding the same numbers in another
// order can put a glyph on the other side of a quarter, and a bitmap that the
// prepass did not request is missing from the frame.
class GlyphPen {
public:
    GlyphPen(FontInterface* font, double font_size, double scale, double start, double spacing)
        : px_(font_size * scale), subpixel_(subpixel(font, px_)),
          // The atlas rounds sizes to 1/64 pixel. So does this, for the same
          // reason: the two compute the scale separately.
          scale_(font_size > 0 ? std::round(px_ * 64) / 64 / font_size : scale), at_(start), spacing_(spacing) {}
    static bool subpixel(const FontInterface* font, double px) {
        return font->positions_subpixel() && px <= kSubpixelTextMax;
    }
    bool subpixel() const { return subpixel_; }
    double px() const { return px_; }
    // Returns the id of the bitmap and moves on. `origin` is where the glyph's
    // bearing counts from: whole raster pixels with subpixel glyphs, and the
    // page's own pixels without.
    uint32_t next(const ShapedGlyph& g, double* origin = nullptr) {
        double from = at_ + g.x_offset;
        at_ += g.x_advance + spacing_;
        uint32_t glyph = g.glyph;
        if (subpixel_) {
            const double quarters = std::clamp(std::floor(from * scale_ * 4 + 0.5), -1e9, 1e9);
            from = std::floor(quarters / 4);
            glyph = subpixel_glyph(glyph, static_cast<uint32_t>(std::max(0.0, quarters - from * 4)));
        }
        if (origin) *origin = from;
        return glyph;
    }
private:
    double px_;
    bool subpixel_;
    double scale_, at_, spacing_;
};

// Keep atlas insertion ordered and on its owner. Only an optional host cache
// preparer sees batches, and only of the misses this prepass actually requests.
class GlyphPreparation {
public:
    explicit GlyphPreparation(const PaintContext& paint)
        : font_(paint.font), atlas_(paint.atlas), batched_(font_->prepares_glyphs()) {}
    void get(FaceHandle face, uint32_t glyph, double px) {
        if (!batched_) { atlas_->get(font_, face, glyph, px); return; }
        if (!atlas_->needs_preparation(font_, face, glyph, &px)) return;
        for (size_t i = 0; i < count_; ++i) {
            const auto& old = requests_[i];
            if (old.face.id == face.id && old.glyph == glyph && old.px == px) return;
        }
        requests_[count_++] = {face, glyph, px};
        if (count_ == requests_.size()) flush();
    }
    void flush() {
        if (!count_) return;
        font_->prepare_glyphs(requests_.data(), count_);
        for (size_t i = 0; i < count_; ++i) {
            const auto& request = requests_[i];
            atlas_->get(font_, request.face, request.glyph, request.px);
        }
        count_ = 0;
    }
private:
    FontInterface* font_;
    GlyphAtlas* atlas_;
    bool batched_;
    std::array<GlyphRasterRequest, 256> requests_{};
    size_t count_ = 0;
};

// What the boxes around one mean for its glyphs.
struct GlyphSurroundings {
    Transform2D transform;
    bool transformed = false;
    // Paint may find that a box around this one has moved, and draw everything
    // in it again.
    bool moved = false;
    // The part of the box's own coordinates that the scrollers around it show,
    // where that is known.
    const Extent* view = nullptr;
};

// Boxes that no scroller shows need no glyphs. This must leave out nothing that
// paint_recursive draws: a glyph packed after the atlas was uploaded is missing
// from the frame. Returns whether it left anything out.
bool prepare_glyphs(const BoxTree& tree, BoxId id, const LayoutContext& ctx,
                    const PaintContext& paint, std::vector<ShapedGlyph>& glyphs, GlyphPreparation& pending,
                    GlyphSurroundings around = {}) {
    static const bool disable_reuse = std::getenv("WEVA_DISABLE_GLYPH_REUSE") != nullptr;
    if (paint.reuse) {
        around.moved |= paint.reuse->tracks_inputs(id);
        const bool skipped = paint.reuse->glyphs_skipped(id);
        if (!disable_reuse && !(skipped && around.moved) && paint.reuse->reuse_glyphs(id)) {
            if (g_paint_profile.on) ++g_paint_profile.glyph_subtrees_reused;
            return skipped;
        }
    }
    const Box& b = tree[id];
    const bool decorated = b.kind != BoxKind::Line && b.kind != BoxKind::AnonymousBlock &&
                           b.kind != BoxKind::AnonymousInline && b.kind != BoxKind::Text;
    if (decorated && b.style && b.width > 0 && b.height > 0) {
        const ComputedStyle* ps = b.parent == kNoBox ? nullptr : tree[b.parent].style;
        Transform2D local;
        if (parse_transform(b.style, ctx, font_size_px(b.style, ps, ctx),
                            b.width, b.height, &local)) {
            around.transform = local.multiply(around.transform);
            around.transformed = true;
            around.view = nullptr;
        }
    }
    const double scale = text_raster_scale(&around.transform);
    if (b.kind == BoxKind::Text && !b.preserved_tab && !b.text.empty() && paint.font && paint.atlas) {
        const FaceHandle face = face_for_run(b, ctx, paint);
        glyphs.clear();
        paint.font->shape(face, b.text, b.font_size, &glyphs);
        const double spacing = paint.font->positions_subpixel()
            ? letter_spacing_of(b.style, ctx, b.font_size) + b.justify_letter_spacing : 0;
        GlyphPen pen(paint.font, b.font_size, b.vertical_text ? 1 : scale, line_offset_of(tree, b), spacing);
        // Blurred shadows composite a separate logical-size coverage mask,
        // counted from the run so that a repeated word can share it.
        GlyphPen logical(paint.font, b.font_size, 1, 0, spacing);
        const bool shadow = !b.vertical_text && (scale != 1 || logical.subpixel()) && b.style &&
                            b.style->get(WEVA_PROP("text-shadow")) != "none" &&
                            !b.style->get(WEVA_PROP("text-shadow")).empty();
        for (const ShapedGlyph& g : glyphs) {
            pending.get(face, pen.next(g), pen.px());
            if (shadow) pending.get(face, logical.next(g), logical.px());
        }
    }
    // Control overlays draw text no box carries; their glyphs go into the
    // same single up-front upload.
    ControlText t;
    if (paint.font && paint.atlas && is_form_control(b) &&
        (!b.style || b.style->get(WEVA_PROP("content-visibility")) != "hidden") && form_control_text(b, &t)) {
        const ComputedStyle* ps = b.parent == kNoBox ? nullptr : tree[b.parent].style;
        const double fs = b.style ? font_size_px(b.style, ps, ctx) : ctx.root_font_size_px;
        const FaceHandle face = face_for_run(b, ctx, paint);
        glyphs.clear();
        paint.font->shape(face, t.text, fs, &glyphs);
        GlyphPen pen(paint.font, fs, scale, 0, letter_spacing_of(b.style, ctx, fs));
        for (const ShapedGlyph& g : glyphs) pending.get(face, pen.next(g), pen.px());
    }
    Extent shown;
    if (decorated && b.style && !around.transformed && clips_children(b.style)) {
        shown.add(-1, -1, b.width + 1, b.height + 1);   // the scissor is in whole pixels
        if (const Extent* outer = around.view) {
            shown.x0 = std::max(shown.x0, outer->x0); shown.y0 = std::max(shown.y0, outer->y0);
            shown.x1 = std::min(shown.x1, outer->x1); shown.y1 = std::min(shown.y1, outer->y1);
        }
        around.view = &shown;
    }
    bool skipped = false;
    for (BoxId c : tree.children(id)) {
        const Box& child = tree[c];
        const double x = child.x - b.scroll_x + child.sticky_offset_x, y = child.y - b.scroll_y + child.sticky_offset_y;
        Extent inside;
        GlyphSurroundings below = around;
        below.view = nullptr;
        if (around.view && child.subtree_known && !child.has_sticky && !child.ink.empty() &&
            !subtree_has_overflow_escape(tree, c)) {
            inside = {around.view->x0 - x, around.view->y0 - y, around.view->x1 - x, around.view->y1 - y};
            if (child.ink.x1 + kGlyphLean < inside.x0 || child.ink.x0 - kGlyphLean > inside.x1 ||
                child.ink.y1 + kGlyphLean < inside.y0 || child.ink.y0 - kGlyphLean > inside.y1) {
                skipped = true;
                if (paint.reuse) paint.reuse->set_glyphs_skipped(c, true);
                continue;
            }
            below.view = &inside;
        }
        skipped |= prepare_glyphs(tree, c, ctx, paint, glyphs, pending, below);
    }
    if (paint.reuse) paint.reuse->set_glyphs_skipped(id, skipped);
    return skipped;
}

// The open list's labels, into the same up-front upload. Without this the
// popup's glyphs go into the atlas AFTER the tree's draws have referenced it,
// and the re-pack turns every word on the page into a smear of the wrong
// texels -- which is exactly what a screenshot with a dropdown open showed.
struct PopupTextStyle {
    const ComputedStyle* style;
    FaceHandle face;
    double size;
};
PopupTextStyle popup_text_style(const Element& row, const Box& select,
                                double select_size, const LayoutContext& ctx, const PaintContext& paint) {
    const auto* style = paint.styles ? paint.styles->style_of(row) : select.style;
    const auto* parent = row.parent() && row.parent()->is_element() && paint.styles
        ? paint.styles->style_of(static_cast<const Element&>(*row.parent())) : select.style;
    const int weight = paint.styles ? resolve_font_weight(style) : row.tag_name() == "optgroup" ? 700 : resolve_font_weight(style);
    const auto base_face = family_face(style, ctx, paint);
    const auto face = paint.font ? paint.font->variant(base_face, weight, resolve_font_italic(style)) : base_face;
    return {style, face, paint.styles && style ? font_size_px(style, parent, ctx) : select_size};
}
void prepare_popup_glyphs(const BoxTree& tree, const LayoutContext& ctx,
                          const PaintContext& paint, std::vector<ShapedGlyph>& glyphs, GlyphPreparation& pending) {
    const Element* select = paint.popup.element;
    if (!select || !paint.font || !paint.atlas) return;
    for (int i = 0; i < tree.size(); ++i) {
        const Box& b = tree[i];
        if (b.element != select || b.kind != BoxKind::Block) continue;
        const ComputedStyle* ps = b.parent == kNoBox ? nullptr : tree[b.parent].style;
        const double fs = b.style ? font_size_px(b.style, ps, ctx) : ctx.root_font_size_px;
        for (const Element* option : select_rows(*select)) {
            glyphs.clear();
            const bool group = option->tag_name() == "optgroup";
            const auto text = popup_text_style(*option, b, fs, ctx, paint);
            const auto label = group ? std::string(option->get_attribute("label")) : option_label(*option);
            paint.font->shape(text.face, label, text.size, &glyphs);
            GlyphPen pen(paint.font, text.size, 1, 0, letter_spacing_of(text.style, ctx, text.size));
            for (const ShapedGlyph& g : glyphs) pending.get(text.face, pen.next(g), pen.px());
        }
        return;
    }
}

// Whether anything here needs a texture rasterized. Named for what it asks
// rather than for gradients: an image layer needs one just as much, and while
// this only counted gradients a `background-image: url(...)` took the plain
// colour path and never reached the rasterizer at all.
bool has_paintable_layer(const std::vector<BackgroundLayer>& layers) {
    for (const BackgroundLayer& l : layers) {
        if (l.is_gradient || l.image) return true;
    }
    return false;
}

// Paints `layers` over `color` across `area` as ONE textured mesh: the layers
// are rasterized together into an RGBA texture the size of the area (capped,
// the UVs scale), and the rounded rectangle samples it. Rendering the
// gradient itself as geometry would need per-pixel maths the canvas cannot
// do; a texture per box is exact and one draw. Returns false when there is
// nothing textured to paint, so the caller paints the plain colour.
bool paint_layered_background(const std::vector<BackgroundLayer>& layers, const LinearColor& color,
                              const Rect& area, const BorderRadii& radii, const LayoutContext& ctx,
                              double font_size, const PaintContext& paint, double opacity = 1,
                              const Transform2D* xf = nullptr, const ClipNode* clip = nullptr,
                              const ColorFilter* filter = nullptr,
                              const ComputedStyle* style = nullptr,
                              const BackgroundLayer* replaced = nullptr) {
    if (!has_paintable_layer(layers) || !paint.backend || area.width <= 0 || area.height <= 0) {
        return false;
    }
    ProfileScope prof(&g_paint_profile.backgrounds);
    // A texel per pixel, capped -- except for a background with no
    // discontinuity in it, which the bilinear filter reconstructs from far
    // fewer.
    const double cap = background_texture_side(layers, area.width, area.height, kSmoothGradientTexels, ctx, font_size);
    const int tex_w = static_cast<int>(std::min(cap, std::ceil(area.width)));
    const int tex_h = static_cast<int>(std::min(cap, std::ceil(area.height)));
    // Rasterizing is a texel per pixel of the box, so an unchanged background
    // is looked up rather than redrawn. See TextureCache.
    std::string key, shared_key;
    TextureHandle tex;
    if (paint.texture_cache && (style || replaced)) {
        if (replaced) {
            key = replaced_image_key(*replaced, area, tex_w, tex_h, ctx, font_size, filter);
            // Keep the expensive high-resolution downsample in the bounded
            // pixel LRU when an unmounted screen releases its GPU textures.
            shared_key = key;
        } else {
            key = background_key(style, color, area.width, area.height, radii, font_size, 0, filter,
                                 &layers, tex_w, tex_h);
            shared_key = shared_background_key("layers", key, layers, ctx);
            append_image_versions(key, layers);
            if (!shared_key.empty()) append_image_versions(shared_key, layers);
        }
        tex = paint.texture_cache->get(key);
    }
    if (!tex) {
        const std::optional<ColorFilter> job_filter =
            filter ? std::optional<ColorFilter>(*filter) : std::nullopt;
        // Resolved here: the job runs off this thread, and resolving parses.
        const std::shared_ptr<const BackgroundPlan> plan =
            prepare_background(layers, color, area.width, area.height, tex_w, tex_h, ctx, font_size);
        tex = make_texture(paint, tex_w, tex_h, "layers", raster_cost(*plan), shared_key,
                           [=](std::vector<uint8_t>* rgba) {
            rasterize_background(*plan, rgba);
            if (job_filter) filter_rgba(rgba, *job_filter);
        });
        if (paint.texture_cache && !key.empty()) paint.texture_cache->put(key, tex);
        else if (paint.owned_textures) paint.owned_textures->push_back(tex);
    }

    Mesh mesh;
    // Antialiased like any other fill. It is tempting to think the rasterized
    // layer already carries the corner's coverage in its own alpha -- it is
    // what rounded_coverage() exists for -- but that only happens in
    // rasterize_background_PADDED, and this path calls the plain one. The
    // corner here is the mesh's, so it needs the mesh's coverage ramp, and
    // without it every gradient-filled rounded box had a hard staircase edge.
    // A conic-gradient ring showed it worst, having nothing but curve.
    //
    // The feather vertices take their UVs from position like the rest, so they
    // land just outside [0,1]; both backends clamp.
    tessellate_rounded_rect(area, radii, LinearColor::white(), &mesh);
    for (Vertex& v : mesh.vertices) {
        v.tex_coord = {static_cast<float>((v.position.x - area.x) / area.width),
                       static_cast<float>((v.position.y - area.y) / area.height)};
    }
    draw_mesh(std::move(mesh), paint.backend, tex, opacity, xf, clip);
    return true;
}

// One source parser for painting and the cache's live-reference sweep.
std::string_view border_image_url(const ComputedStyle* style) {
    std::string_view raw = trim_view(get(style, WEVA_PROP("border-image-source")));
    if (raw.empty() || raw == "none" || raw.find("gradient(") != std::string_view::npos) return {};
    if (raw.size() > 5 && raw.substr(0, 4) == "url(") {
        raw = trim_view(raw.substr(4, raw.size() - 5));
        if (raw.size() >= 2 && (raw.front() == '"' || raw.front() == char(39)))
            raw = raw.substr(1, raw.size() - 2);
    }
    return raw;
}

const DecodedImage* border_image_source(const Box& b, const PaintContext& paint) {
    if (!paint.images || !b.style) return nullptr;
    return paint.images->get(border_image_url(b.style));
}

// What decides a border image's pixels, as a string.
//
// The resolved BorderImage rather than only the raw CSS: `border-image-width`
// is a multiple of the used border width, so two boxes with identical
// declarations and different borders are different pictures. The source URL
// still comes from the CSS, since the decoded image behind it is cached by
// path and cannot change under us.
std::string border_image_key(const ComputedStyle* style, double w, double h,
                             const BorderImage& bi) {
    std::string k;
    k.reserve(160);
    const auto num = [&](double v) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.3f;", v);
        k += buf;
    };
    num(w);
    num(h);
    num(bi.slice.top);
    num(bi.slice.right);
    num(bi.slice.bottom);
    num(bi.slice.left);
    k += bi.slice.fill ? "f;" : ";";
    num(bi.width.top);
    num(bi.width.right);
    num(bi.width.bottom);
    num(bi.width.left);
    num(static_cast<double>(static_cast<int>(bi.repeat_x)));
    num(static_cast<double>(static_cast<int>(bi.repeat_y)));
    k += get(style, WEVA_PROP("border-image-source"));
    k += '|';
    return k;
}

// A nine-sliced border image over the border box, as one textured quad.
//
// CSS Backgrounds L3 s6.1: when a border image is drawn it REPLACES the border
// style beneath it, which is why the idiom is `border: 16px solid transparent`
// -- the border reserves the space and the image fills it.
//
// Returns false when there is nothing to draw, and the caller paints the
// ordinary border instead.
bool paint_border_image(const Box& b, const Rect& border_box, const LayoutContext& ctx,
                        double font_size, const PaintContext& paint, double opacity,
                        const Transform2D* xf, const ClipNode* clip, const ColorFilter* filter) {
    const std::string_view raw = get(b.style, WEVA_PROP("border-image-source"));
    if (raw.empty() || raw == "none" || !paint.backend || border_box.width <= 0 || border_box.height <= 0) return false;
    const auto resolve = [&](const DecodedImage* image, BorderImage* bi) {
        return resolve_border_image(b.style, image, b.border_top, b.border_right, b.border_bottom, b.border_left,
                                    b.width, b.height, ctx, font_size, bi);
    };
    const BorderImageWidths outset = border_image_outset(b.style, b.border_top, b.border_right, b.border_bottom,
                                                         b.border_left, ctx, font_size);
    const Rect area(border_box.x - outset.left, border_box.y - outset.top,
                    border_box.width + outset.left + outset.right, border_box.height + outset.top + outset.bottom);
    const double cap = image_texture_side(area.width, area.height);
    const int tex_w = static_cast<int>(std::min(cap, std::ceil(area.width)));
    const int tex_h = static_cast<int>(std::min(cap, std::ceil(area.height)));

    // A gradient has no size of its own, so it takes the area's.
    const DecodedImage* source = border_image_source(b, paint);
    DecodedImage generated;
    std::vector<BackgroundLayer> gradient;
    if (!source && raw.find("gradient(") != std::string_view::npos) {
        gradient.resize(1);
        gradient[0].is_gradient = true;
        if (!parse_gradient(raw, resolve_color(b.style, "color"), &gradient[0].gradient)) return false;
        generated.width = static_cast<int>(std::ceil(area.width));
        generated.height = static_cast<int>(std::ceil(area.height));
        if (generated.width > cap || generated.height > cap) return false;
        source = &generated;
    }
    BorderImage bi;
    if (!source || !resolve(source, &bi)) return false;

    // Cached, like a rasterized background and for the same reason, which
    // measurement made unarguable: twelve 9-sliced panels on a page with an
    // animation running cost 5.014 ms a frame without this and 0.072 ms with
    // an ordinary border. A border image does not change while its box does
    // not, and re-slicing it sixty times a second is the whole cost.
    std::string key;
    TextureHandle tex;
    if (paint.texture_cache) {
        key = border_image_key(b.style, area.width, area.height, bi);
        if (source == &generated) {
            append_texture_input(key, resolve_color(b.style, "color"));
            append_texture_input(key, font_size);
            append_texture_input(key, ctx.viewport_width_px);
            append_texture_input(key, ctx.viewport_height_px);
        }
        append_texture_input(key, source->resource_version);
        append_filter_input(key, filter);
        tex = paint.texture_cache->get(key);
    }
    if (!tex) {
        std::vector<uint8_t> rgba;
        if (source == &generated)
            rasterize_background(gradient, LinearColor::transparent(), generated.width, generated.height,
                                 generated.width, generated.height, ctx, font_size, &generated.rgba);
        rasterize_border_image(bi, area.width, area.height, tex_w, tex_h, &rgba);
        if (rgba.empty()) return false;
        if (filter) filter_rgba(&rgba, *filter);
        tex = paint.backend->generate_texture(rgba, {tex_w, tex_h});
        if (paint.texture_cache && !key.empty()) paint.texture_cache->put(key, tex);
        else if (paint.owned_textures) paint.owned_textures->push_back(tex);
    }

    Mesh mesh;
    // Square corners: the border image carries its own shape in its alpha, and
    // a rounded mesh would cut the sprite's corners off.
    tessellate_rounded_rect(area, BorderRadii::zero(), LinearColor::white(), &mesh);
    for (Vertex& v : mesh.vertices) {
        v.tex_coord = {static_cast<float>((v.position.x - area.x) / area.width),
                       static_cast<float>((v.position.y - area.y) / area.height)};
    }
    draw_mesh(std::move(mesh), paint.backend, tex, opacity, xf, clip);
    return true;
}

// An <img>'s pixels, expressed as a background layer on its content box.
//
// Deliberately not a new painting path. `object-fit` and `background-size` are
// the same four behaviours under different names, and `object-position` and
// `background-position` are the same placement, so the layer machinery that
// already rasterizes, tiles, clips and caches is exactly what an image needs.
// The two differences are spelled out below rather than papered over.
std::vector<BackgroundLayer> replaced_layer(const Box& b, const PaintContext& paint) {
    if (!paint.images || !b.style) return {};
    std::string_view src = b.list_marker_image;   // an image list marker has no element
    if (src.empty()) {
        if (!b.element || b.element->tag_name() != "img") return {};
        src = b.element->get_attribute("src");
    }
    if (src.empty()) return {};
    const DecodedImage* image = paint.images->get(src, b.element &&
        b.element->get_attribute("decoding") == "async");
    if (!image) return {};

    BackgroundLayer layer;
    layer.is_gradient = false;
    layer.image = image;
    layer.url.assign(src);
    // An image is drawn once, never tiled: `background-repeat` has no
    // object-fit counterpart and repeating one would be nothing a browser does.
    layer.repeat_x = false;
    layer.repeat_y = false;

    const std::string_view fit = get(b.style, WEVA_PROP("object-fit"));
    if (fit == "contain" || fit == "scale-down") {
        layer.size_x = "contain";
    } else if (fit == "cover") {
        layer.size_x = "cover";
    } else if (fit == "none") {
        layer.size_x = "auto";
        layer.size_y = "auto";
    } else {
        // `fill` is the initial value and stretches to the box, ignoring the
        // aspect ratio -- which `background-size: 100% 100%` says exactly.
        layer.size_x = "100%";
        layer.size_y = "100%";
    }

    // The other difference: object-position centres by default where
    // background-position starts at the top left. It is what makes `cover`
    // crop evenly instead of off the bottom right.
    split_position(get(b.style, WEVA_PROP("object-position")), &layer.pos_x, &layer.pos_y);
    return {layer};
}

// The box's background image layers, resolved against its own colour -- and
// against the image store, which is what turns a `url(...)` from a string the
// parser kept into pixels the rasterizer can composite.
std::vector<BackgroundLayer> layers_of(const Box& b, const PaintContext& paint) {
    if (!b.style) return {};
    std::vector<BackgroundLayer> layers =
        resolve_background_layers(b.style, resolve_color(b.style, "color"));
    if (paint.images) {
        for (BackgroundLayer& l : layers) {
            if (!l.is_gradient && !l.url.empty()) l.image = paint.images->get(l.url);
        }
    }
    return layers;
}

// Gives glyphs the background of `owner`, whose border box is `area`, under
// their own colour. Each vertex takes the colour where it lies, so a gradient
// runs through the text as it would through the box. Of the image layers only
// the first gradient is used.
void color_text_from_background(const BoxTree& tree, BoxId owner, const Rect& area, const LinearColor& text_color,
                                const LayoutContext& ctx, const PaintContext& paint, Mesh* text) {
    struct Rgba { float r, g, b, a; };
    const auto over = [](const Rgba& top, const Rgba& under) {
        const float rest = under.a * (1 - top.a), a = top.a + rest;
        if (a <= 0) return Rgba{0, 0, 0, 0};
        return Rgba{(top.r * top.a + under.r * rest) / a, (top.g * top.a + under.g * rest) / a,
                    (top.b * top.a + under.b * rest) / a, a};
    };
    const auto srgb = [](const LinearColor& c) {
        return Rgba{linear_to_srgb_f(c.r), linear_to_srgb_f(c.g), linear_to_srgb_f(c.b), c.a};
    };
    const Box& b = tree[owner];
    const Rgba own = srgb(text_color), base = srgb(resolve_color(b.style, "background-color"));
    const std::vector<BackgroundLayer> layers = layers_of(b, paint);
    const auto gradient = std::find_if(layers.begin(), layers.end(), [](const auto& l) { return l.is_gradient; });
    const double font_size = font_size_px(b.style, b.parent == kNoBox ? nullptr : tree[b.parent].style, ctx);
    for (Vertex& v : text->vertices) {
        Rgba c = base;
        if (gradient != layers.end()) {
            float at[4];
            sample_gradient(gradient->gradient, v.position.x - area.x, v.position.y - area.y,
                            std::max(1.0, area.width), std::max(1.0, area.height), ctx, font_size, at);
            c = over({at[0], at[1], at[2], at[3]}, c);
        }
        c = over(own, c);
        v.color = LinearColor(srgb_to_linear_f(c.r), srgb_to_linear_f(c.g), srgb_to_linear_f(c.b), c.a);
    }
}

// A blurred text-shadow, done by blurring the run rather than stacking copies
// of it.
//
// This used to draw the glyphs 25 times on a 5x5 grid spaced one sigma apart,
// weighted like a Gaussian. At a small blur that passes for one; at a large one
// the copies simply do not overlap, and a 110px glyph with a 24px blur came out
// as a visible lattice of ghosts around the letter rather than a glow.
//
// So the run is composited into its own buffer from the glyph atlas, blurred
// with the same blur_rgba() that `filter: blur()` uses, and drawn as ONE
// textured quad. Better and cheaper: one draw instead of twenty-five.
void paint_blurred_text_shadow(std::string_view text, double x, double baseline_y,
                               double font_size, double letter_spacing, const FaceHandle& face,
                               const Shadow& sh, const PaintContext& paint, double opacity,
                               const Transform2D* xf, const ClipNode* clip,
                               const ColorFilter* filter) {
    if (!paint.font || !paint.atlas || !paint.backend || text.empty()) return;

    // The blurred image depends on the run and the shadow, not on where the
    // run sits, so a glow that has not changed is blurred once. Neon-style
    // pages stack several of these and they were the whole cost of a pass.
    std::string key;
    if (paint.texture_cache) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "ts|%.3f;%.3f;%llu;%.3f;%.4f;%.4f;%.4f;%.4f;%.3f;%.3f|",
                      font_size, letter_spacing, static_cast<unsigned long long>(face.id), sh.blur,
                      sh.color.r, sh.color.g, sh.color.b, sh.color.a, sh.x, sh.y);
        key = buf;
        append_filter_input(key, filter);
        key.append(text);
    }

    std::vector<ShapedGlyph> glyphs;
    paint.font->shape(face, text, font_size, &glyphs);

    // Where the run's ink actually is, so the buffer is the run's size rather
    // than the page's.
    struct Placed { const GlyphSlot* slot; double gx, gy; };
    std::vector<Placed> placed;
    double lo_x = 1e300, lo_y = 1e300, hi_x = -1e300, hi_y = -1e300;
    GlyphPen pen(paint.font, font_size, 1, 0, letter_spacing);
    for (const ShapedGlyph& g : glyphs) {
        double origin;
        const uint32_t glyph = pen.next(g, &origin);
        const GlyphSlot* slot = paint.atlas->get(paint.font, face, glyph, font_size);
        if (slot && slot->width > 0 && slot->height > 0) {
            const double gx = origin + slot->bearing_x;
            const double gy = -g.y_offset - slot->bearing_y;
            placed.push_back({slot, gx, gy});
            lo_x = std::min(lo_x, gx);
            lo_y = std::min(lo_y, gy);
            hi_x = std::max(hi_x, gx + slot->width);
            hi_y = std::max(hi_y, gy + slot->height);
        }
    }
    if (placed.empty()) return;

    const double sigma = sh.blur * 0.5;
    const double ink_w = hi_x - lo_x, ink_h = hi_y - lo_y;
    // The most a blur this wide can leave of the ink. Below half a level the
    // shadow has spread until nothing of it shows.
    const double peak = std::min(1.0, ink_w * ink_h / (2 * 3.14159265358979323846 * sigma * sigma));
    if (peak * 255 < 0.5) return;
    // One texel per pixel, until neighbours would differ by less than a level:
    // the steepest slope of a Gaussian is 0.6 of its peak per sigma. The page
    // chooses the blur, so its texture must not grow with it. The longest
    // side is the atlas's own limit.
    const double scale = std::min({1.0, std::max(8.0, 0.6 * 255 * peak) / sigma,
                                   2048 / (std::max(ink_w, ink_h) + 6 * sigma)});
    const int pad = std::max(1, static_cast<int>(std::ceil(sigma * scale * 3.0)));
    const int w = static_cast<int>(std::ceil(ink_w * scale)) + 2 * pad;
    const int h = static_cast<int>(std::ceil(ink_h * scale)) + 2 * pad;

    const auto draw = [&](TextureHandle tex) {
        const Rect area(x + sh.x + lo_x - pad / scale, baseline_y + sh.y + lo_y - pad / scale, w / scale,
                        h / scale);
        Mesh mesh;
        tessellate_rect(area, LinearColor::white(), &mesh, false);
        for (Vertex& v : mesh.vertices) {
            v.tex_coord = {static_cast<float>((v.position.x - area.x) / area.width),
                           static_cast<float>((v.position.y - area.y) / area.height)};
        }
        draw_mesh(std::move(mesh), paint.backend, tex, opacity, xf, clip);
    };
    TextureHandle cached;
    if (!key.empty()) cached = paint.texture_cache->get(key);
    if (cached) return draw(cached);

    // Coverage first: on a coarser grid several atlas texels share one here.
    std::vector<float> coverage(static_cast<size_t>(w) * h, 0.0f);
    const std::vector<uint8_t>& atlas = paint.atlas->pixels();
    const int aw = paint.atlas->width();
    const LinearColor col = filter ? filter_color(sh.color, *filter) : sh.color;
    // Texels are sRGB; the resolved colour is linear.
    const auto byte = [](float v) { return static_cast<uint8_t>(std::lround(linear_to_srgb_f(v) * 255.0f)); };
    for (const Placed& p : placed) {
        const long px = std::lround(p.gx - lo_x), py = std::lround(p.gy - lo_y);
        for (int gy = 0; gy < p.slot->height; ++gy) {
            const int dy = static_cast<int>((py + gy) * scale) + pad;
            if (dy < 0 || dy >= h) continue;
            for (int gx = 0; gx < p.slot->width; ++gx) {
                const int dx = static_cast<int>((px + gx) * scale) + pad;
                if (dx < 0 || dx >= w) continue;
                const size_t src = (static_cast<size_t>(p.slot->y + gy) * aw + p.slot->x + gx) * 4;
                if (src + 3 >= atlas.size()) continue;
                const float cov = atlas[src + 3];
                float& d = coverage[static_cast<size_t>(dy) * w + dx];
                // Overlapping glyphs keep the strongest coverage rather than
                // summing, or a kerned pair darkens where it overlaps.
                d = scale < 1 ? d + cov * static_cast<float>(scale * scale) : std::max(d, cov);
            }
        }
    }
    // Straight alpha, which is what blur_rgba expects; the shadow's colour is
    // flat and only its coverage varies.
    const uint8_t cr = byte(col.r), cg = byte(col.g), cb = byte(col.b);
    std::vector<uint8_t> rgba(coverage.size() * 4, 0);
    for (size_t i = 0; i < coverage.size(); ++i) {
        const uint8_t a = static_cast<uint8_t>(std::min(255.0f, coverage[i]) * col.a);
        if (a == 0) continue;
        uint8_t* d = rgba.data() + i * 4;
        d[0] = cr;
        d[1] = cg;
        d[2] = cb;
        d[3] = a;
    }
    // The stamping above reads the atlas, which later text may grow, so only
    // the blur waits for the pass's other rasters.
    // Not shared: the glyphs come from this document's atlas and fonts.
    const TextureHandle tex = make_texture(paint, w, h, "text", blur_cost(w, h, 1), std::string(),
                                           [rgba = std::move(rgba), w, h, sigma = sigma * scale](std::vector<uint8_t>* out) mutable {
        blur_flat_rgba(&rgba, w, h, sigma);
        *out = std::move(rgba);
    });
    if (paint.texture_cache && !key.empty()) paint.texture_cache->put(key, tex);
    else if (paint.owned_textures) paint.owned_textures->push_back(tex);
    draw(tex);
}

// How wide `text` is when laid out the way `run` was. Used for both ends of a
// selection band and for where the cursor sits: measuring rather than guessing
// keeps the band on the glyphs at any letter-spacing.
double measured_width(std::string_view text, const Box& run, const LinearColor&,
                      const PaintContext& paint, const FaceHandle& face, double spacing) {
    if (run.preserved_tab) return text.empty() ? 0 : run.width;
    return text_advance(text, run.font_size, paint, face, spacing);
}

// The band behind the selected part of one run. `from`/`to` are byte offsets
// into the run's own text, already clipped to it.
void paint_selection_band(const Box& b, double x, double y, size_t from, size_t to,
                          const LinearColor& text_color, const PaintContext& paint,
                          const FaceHandle& face, double spacing, RenderInterface* backend,
                          double opacity, const Transform2D* xf, const ClipNode* clip,
                          const ColorFilter* filter, bool underline = false) {
    if (from >= to || to > b.text.size()) return;
    const double start = measured_width(b.text.substr(0, from), b, text_color, paint, face, spacing);
    const double end = measured_width(b.text.substr(0, to), b, text_color, paint, face, spacing);
    if (end <= start) return;
    // The ::selection colour of the field the run belongs to; the caret's
    // element is that field, since a band is only drawn in the focused one.
    const LinearColor band = selection_band_color(paint, paint.caret.element);
    Mesh mesh;
    const double height = b.height > 0 ? b.height : b.font_size;
    tessellate_rect(Rect(x + start, underline ? y + height - 1 : y, end - start,
                        underline ? 1 : height), underline ? text_color : band, &mesh, false);
    draw_mesh(std::move(mesh), backend, {}, opacity, xf, clip, filter);
}

// CSS UI L4 3: the outline, a ring OUTSIDE the border box, offset by
// `outline-offset` and following the border's curvature. It takes no layout
// space, which is why it can be drawn from the box's own geometry with nothing
// else to consult.
//
// The UA stylesheet has drawn a focus ring on `:focus-visible` since the sheet
// was written; nothing painted it, so tabbing through a document moved a focus
// nobody could see, and an author using `outline` for emphasis got silence.
void paint_outline(const Box& b, double x, double y, const LayoutContext& ctx,
                   const BorderRadii& radii, const PaintContext& paint, double opacity,
                   const Transform2D* xf, const ClipNode* clip, const ColorFilter* filter) {
    if (!b.style) return;
    const std::string_view style = get(b.style, WEVA_PROP("outline-style"));
    if (style.empty() || ci_equal(style, "none") || ci_equal(style, "hidden")) return;
    const double fs = b.font_size > 0 ? b.font_size : ctx.root_font_size_px;
    double width = resolve_length(b.style, "outline-width", ctx, fs).pixels;
    // `auto` is a ring the UA picks; ours is a hairline, which is what the
    // shorthand leaves behind when only a colour and `auto` were given.
    if (width <= 0 && ci_equal(style, "auto")) width = 1;
    if (width <= 0) return;
    const double offset = resolve_length(b.style, "outline-offset", ctx, fs).pixels;

    // `outline-color` defaults to the text colour, as `currentColor` does, and
    // that is also what `auto` means in practice.
    LinearColor color = resolve_color(b.style, "outline-color");
    if (color.a <= 0) color = resolve_color(b.style, "color");
    if (color.a <= 0) return;

    const double grow = offset + width;
    const Rect outer(x - grow, y - grow, b.width + grow * 2, b.height + grow * 2);
    if (outer.width <= 0 || outer.height <= 0) return;
    // The curve grows with the ring, so a rounded box gets a rounded outline
    // rather than a square one standing off its corners.
    const auto grown = [&](const CornerRadius& c) {
        return CornerRadius(c.x_radius > 0 ? c.x_radius + grow : 0,
                            c.y_radius > 0 ? c.y_radius + grow : 0);
    };
    const BorderRadii outer_radii(grown(radii.top_left), grown(radii.top_right),
                                  grown(radii.bottom_right), grown(radii.bottom_left));
    const LinearColor colors[4] = {color, color, color, color};
    Mesh mesh;
    tessellate_border(outer, outer_radii, width, width, width, width, colors, &mesh);
    draw_mesh(std::move(mesh), paint.backend, {}, opacity, xf, clip, filter);
}

// CSS permits UA-dependent inset/outset shading. Match the softened bevels
// measured in Chrome 152: change sRGB brightness, preserving hue and alpha,
// with extra contrast for near-black borders. Do not shade linear RGB directly.
LinearColor bevel_color(const ComputedStyle* style, std::string_view property, bool dark) {
    ProfileScope prof(&g_paint_profile.colors);
    const auto* value=style->parsed(CssPropertyRegistry::instance().id_of(property));
    if (!value || value->kind()!=CssValueKind::Color) return LinearColor::transparent();
    const auto& source=static_cast<const CssColor&>(*value);
    const double luminance=.2126*srgb_byte_to_linear(source.r)+
                           .7152*srgb_byte_to_linear(source.g)+.0722*srgb_byte_to_linear(source.b);
    const auto adjust = [](const CssColor& input, bool lighter) {
        CssColor result=input;
        const float maximum=std::max({input.r,input.g,input.b})/255.f;
        if (maximum==0) {
            result.r=result.g=result.b=lighter ? 84 : 0;
            return result;
        }
        const float factor=(lighter ? std::min(1.f,maximum+.33f) : std::max(0.f,maximum-.33f))/maximum;
        const auto channel = [&](uint8_t byte) {
            const float normalized=std::clamp((byte/255.f)*factor,0.f,1.f);
            // 256 bins, with 1.0 kept in the final bin (Chrome's color quantizer).
            return static_cast<uint8_t>(normalized*std::nextafter(256.f,0.f));
        };
        result.r=channel(input.r); result.g=channel(input.g); result.b=channel(input.b);
        return result;
    };
    CssColor result=source;
    if (luminance<=.014443845) {
        result=adjust(source,true);
        if (!dark) result=adjust(result,true);
    } else if (dark || luminance<=.83077) {
        result=adjust(source,!dark);
    }
    return LinearColor::from_srgb(result.r,result.g,result.b,result.a);
}

bool border_keyword(std::string_view value, std::string_view keyword) {
    if (value.size()!=keyword.size()) return false;
    for (size_t i=0; i<value.size(); ++i) {
        char c=value[i];
        if (c>='A' && c<='Z') c=static_cast<char>(c-'A'+'a');
        if (c!=keyword[i]) return false;
    }
    return true;
}

bool collapsed_table_part(const Box& b) {
    return is_table_display(b.display) && b.display != DisplayKind::TableCaption &&
           border_keyword(get(b.style, WEVA_PROP("border-collapse")), "collapse");
}

void paint_table_borders(const std::vector<TableBorderSegment>& segments, double x, double y,
                         const PaintContext& paint, const PaintState& state, const Transform2D* xf) {
    Mesh mesh;
    static const char* colors[] = {"border-top-color", "border-right-color", "border-bottom-color", "border-left-color"};
    for (const auto& segment : segments) {
        const auto* style = paint.styles && segment.element ? paint.styles->style_of(*segment.element) : segment.fallback_style;
        if (!style) continue;
        auto property = std::string_view(colors[static_cast<int>(segment.border.side)]);
        if (get(style, property).empty() || border_keyword(get(style, property), "currentcolor")) property = "color";
        const auto color = resolve_color(style, property);
        const double width = segment.border.used_width();
        if (width <= 0 || color.a <= 0) continue;
        const auto rect = [&](double along, double across, double length, double thickness) {
            return segment.horizontal ? Rect(x + segment.x + along, y + segment.y + across, length, thickness)
                                      : Rect(x + segment.x + across, y + segment.y + along, thickness, length);
        };
        const auto fill = [&](double across, double thickness, const LinearColor& tint) {
            tessellate_rect(rect(-segment.start_extension, across, segment.length + segment.start_extension + segment.end_extension, thickness), tint, &mesh, false);
        };
        const auto kind = segment.border.style;
        if (kind == TableBorderStyle::Double && width >= 3) {
            const double stripe = width / 3;
            fill(-width * .5, stripe, color);
            fill(width * .5 - stripe, stripe, color);
        } else if (kind == TableBorderStyle::Dotted || kind == TableBorderStyle::Dashed) {
            const double dash = kind == TableBorderStyle::Dotted ? width : 3 * width;
            const VisibleSpan span = visible_span(xf || !state.scissor ? nullptr : &*state.scissor, segment.horizontal,
                                                  segment.horizontal ? x + segment.x : y + segment.y);
            for_each_dash(segment.length, dash, span.from, span.to, [&](double at, double extent) {
                const Rect r = rect(at, -width * .5, extent, width);
                if (kind == TableBorderStyle::Dotted) {
                    BorderRadii radius;
                    radius.top_left = radius.top_right = radius.bottom_left = radius.bottom_right = {width * .5, width * .5};
                    tessellate_rounded_rect(r, radius, color, &mesh);
                } else tessellate_rect(r, color, &mesh, false);
            });
        } else if (kind == TableBorderStyle::Inset || kind == TableBorderStyle::Ridge ||
                   kind == TableBorderStyle::Outset || kind == TableBorderStyle::Groove) {
            const bool ridge = kind == TableBorderStyle::Inset || kind == TableBorderStyle::Ridge;
            fill(-width * .5, width * .5, bevel_color(style, property, !ridge));
            fill(0, width * .5, bevel_color(style, property, ridge));
        } else fill(-width * .5, width, color);
    }
    draw_mesh(std::move(mesh), paint.backend, {}, state.opacity, xf, state.clip.get(), state.filter.get());
}

// The recursive walk already resolved this box's radii and background color
// for effects and layered backgrounds. Keep one decoration implementation,
// accepting those values so an ordinary fill/border does not resolve them again.
void paint_resolved_decorations(const Box& b, const Rect& border_box, const BorderRadii& radii,
                                const LinearColor& bg, Mesh* out, bool with_background,
                                bool skip_border, const Recti* scissor = nullptr) {
    ProfileScope prof(&g_paint_profile.decoration_build);
    if (!b.style || b.width <= 0 || b.height <= 0) return;
    // Background under the border: transparent borders reveal it.
    if (with_background && bg.a > 0) tessellate_rounded_rect(border_box, radii, bg, out);
    // A border image replaces the ordinary border, including transparent texels.
    if (!skip_border && !collapsed_table_part(b) &&
        (b.border_top > 0 || b.border_right > 0 || b.border_bottom > 0 || b.border_left > 0)) {
        const auto side = [&](std::string_view property, std::string_view style_property, bool leading) {
            const std::string_view raw = get(b.style, property);
            if (raw.empty() || border_keyword(raw,"currentcolor"))
                property="color";
            const std::string_view border_style=get(b.style,style_property);
            const bool inset=border_keyword(border_style,"inset");
            if (inset || border_keyword(border_style,"outset"))
                return bevel_color(b.style,property,inset ? leading : !leading);
            return resolve_color(b.style, property);
        };
        const LinearColor colors[4] = {side("border-top-color","border-top-style",true),
                                       side("border-right-color","border-right-style",false),
                                       side("border-bottom-color","border-bottom-style",false),
                                       side("border-left-color","border-left-style",true)};
        tessellate_border(border_box, radii, b.border_top, b.border_right, b.border_bottom,
                          b.border_left, colors, out);
    }

    // CSS Multi-column §7: the column rule, drawn in the middle of each gap
    // between two columns that both have content, for the height of the
    // balanced set they are in, taking no space of its own. Its
    // width and style are the border's kinds; `none` and `hidden` draw
    // nothing, and a width wider than the gap is clipped to it.
    if (b.is_multicol && b.column_count_used > 0 && !b.column_sets.empty() && b.style) {
        const std::string_view rule_style = get(b.style, WEVA_PROP("column-rule-style"));
        if (!rule_style.empty() && !border_keyword(rule_style, "none") && !border_keyword(rule_style, "hidden")) {
            double width = std::min(b.column_rule_width_used, b.column_gap_used);
            if (width > 0) {
                const std::string_view raw_color = get(b.style, WEVA_PROP("column-rule-color"));
                const LinearColor color = resolve_color(b.style, raw_color.empty() || border_keyword(raw_color, "currentcolor") ? "color" : "column-rule-color");
                const bool rtl = ci_equal(get(b.style, WEVA_PROP("direction")), "rtl");
                const double content_left = border_box.x + b.border_left + b.padding_left;
                const double content_width = b.content_width();
                const double stride = (content_width + b.column_gap_used) / b.column_count_used;
                for (const ColumnSet& set : b.column_sets) {
                    const VisibleSpan span = visible_span(scissor, false, border_box.y + set.top);
                    for (int k = 1; k < set.columns; ++k) {
                        // The gap before column k, from the previous column's right edge.
                        const double gap_start = rtl ? content_width - k * stride + (stride - b.column_width_used) - b.column_gap_used
                                                     : k * stride - b.column_gap_used;
                        const double x = content_left + gap_start + (b.column_gap_used - width) * 0.5;
                        const Rect rule(x, border_box.y + set.top, width, set.height);
                        if (border_keyword(rule_style, "double") && width >= 3) {
                            const double stripe = width / 3;
                            tessellate_rect(Rect(rule.x, rule.y, stripe, rule.height), color, out, false);
                            tessellate_rect(Rect(rule.x + width - stripe, rule.y, stripe, rule.height), color, out, false);
                        } else if (border_keyword(rule_style, "dotted") || border_keyword(rule_style, "dashed")) {
                            const double dash = border_keyword(rule_style, "dotted") ? width : 3 * width;
                            for_each_dash(rule.height, dash, span.from, span.to, [&](double at, double extent) {
                                tessellate_rect(Rect(rule.x, rule.y + at, width, extent), color, out, false);
                            });
                        } else {
                            tessellate_rect(rule, color, out, false);
                        }
                    }
                }
            }
        }
    }
}

// The element a box belongs to: itself if it has one, otherwise the nearest
// ancestor that does. A text run has none of its own.
const Element* owner_element(const BoxTree& tree, BoxId id) {
    for (BoxId b = id; b != kNoBox; b = tree[b].parent) {
        if (tree[b].element) return tree[b].element;
    }
    return nullptr;
}

// What to paint of a box. The background of a row or cell stays under the
// collapsed borders of its table even when the box is a layer, so `Own` is a
// table part without its content and `Content` the rest of it. A scroller
// whose layers were lifted out has its bars drawn after them.
enum class BoxPart : uint8_t { Whole, Own, Content, Scrollbars };

struct PaintLayer : LayerPlace {
    BoxPart part = BoxPart::Whole;
    BoxId id = kNoBox;
    double origin_x = 0, origin_y = 0;
    const PaintState* state = nullptr;
};

struct PaintLayers {
    std::vector<PaintLayer> items;
    std::forward_list<PaintState> states;   // one for each box that had some of them as children
};

std::shared_ptr<const OverflowClip> applicable_overflow(const BoxTree& tree, BoxId cb,
        const std::shared_ptr<const OverflowClip>& node, double* scroll_x, double* scroll_y) {
    if (!node) return {};
    auto parent = applicable_overflow(tree, cb, node->parent, scroll_x, scroll_y);
    if (!overflow_clip_applies(tree, node->owner, cb)) {
        *scroll_x += node->scroll_x; *scroll_y += node->scroll_y;
        return parent;
    }
    if (parent == node->parent) return node;
    auto copy = std::make_shared<OverflowClip>(*node);
    copy->parent = std::move(parent);
    return copy;
}

std::shared_ptr<const ClipNode> applicable_clip_polygons(const BoxTree& tree, BoxId cb,
        const std::shared_ptr<const ClipNode>& node) {
    if (!node) return {};
    auto parent = applicable_clip_polygons(tree, cb, node->parent);
    if (node->overflow_owner != kNoBox && !overflow_clip_applies(tree, node->overflow_owner, cb)) return parent;
    if (parent == node->parent) return node;
    auto copy = std::make_shared<ClipNode>(*node);
    copy->parent = std::move(parent);
    return copy;
}

bool inner_table_part(const Box& b) {
    return b.display != DisplayKind::Table && b.display != DisplayKind::InlineTable && collapsed_table_part(b);
}

// Which part of a child belongs to the flow while its parent's `part` is
// painted, if any. `apart`: its layers are painted separately.
std::optional<BoxPart> part_in_flow(const BoxTree& tree, BoxId child, BoxPart part, bool apart) {
    if (!apart && part == BoxPart::Whole) return BoxPart::Whole;
    const StackingLayer at = stacking_layer(tree, child);
    if (at.layer && at.z < 0) {
        if (apart || part == BoxPart::Own) return std::nullopt;
        return BoxPart::Whole;
    }
    const bool table_part = inner_table_part(tree[child]);
    if (part == BoxPart::Own) return table_part ? std::optional<BoxPart>(BoxPart::Own) : std::nullopt;
    if (apart && at.layer) {
        if (!table_part || part == BoxPart::Content) return std::nullopt;
        return BoxPart::Own;
    }
    return table_part ? part : BoxPart::Whole;
}

// Whether nothing this box paints covers anything else it paints: a leaf with a
// background and a glow at the most, since an outer shadow ends at the border
// edge. Its opacity needs no surface of its own.
bool paints_apart(const BoxTree& tree, const Box& b, const LayoutContext& ctx) {
    if (b.first_child != kNoBox || b.kind != BoxKind::Block || b.display == DisplayKind::Table ||
        b.border_top > 0 || b.border_right > 0 || b.border_bottom > 0 || b.border_left > 0 ||
        clips_overflow(b)) return false;
    // Pictures and form controls draw over their own background.
    static constexpr std::string_view plain[] = {"div", "span", "i", "b", "em", "strong", "p", "a", "li", "section"};
    if (b.element ? std::find(std::begin(plain), std::end(plain), b.element->tag_name()) == std::end(plain)
                  : !b.list_marker_image.empty()) return false;
    for (const PropertyName property : {WEVA_PROP("outline-style"), WEVA_PROP("border-image-source"),
                                        WEVA_PROP("filter"), WEVA_PROP("backdrop-filter")}) {
        const std::string_view value = get(b.style, property);
        if (!value.empty() && value != "none") return false;
    }
    const std::string_view shadow = get(b.style, WEVA_PROP("box-shadow"));
    if (shadow.empty() || shadow == "none") return true;
    const ComputedStyle* parent = b.parent == kNoBox ? nullptr : tree[b.parent].style;
    const auto shadows = parse_box_shadows(b.style, ctx, font_size_px(b.style, parent, ctx), LinearColor::black());
    return shadows.size() == 1 && !shadows[0].inset;
}

// `apart`: the layers under this box are painted by a box around it. With
// `layers`, nothing is painted: they are only collected.
// Whether nothing but text is painted in a box. A drop-shadow() follows what is
// painted; here it is a shadow of the border box, which text does not fill.
bool paints_only_text(const BoxTree& tree, BoxId id, const PaintContext& paint) {
    const Box& b = tree[id];
    if (b.kind != BoxKind::Line && b.kind != BoxKind::Text && b.kind != BoxKind::AnonymousBlock &&
        b.kind != BoxKind::AnonymousInline && b.style) {
        if (b.border_top > 0 || b.border_right > 0 || b.border_bottom > 0 || b.border_left > 0 || is_form_control(b) ||
            resolve_color(b.style, "background-color").a > 0 || has_paintable_layer(layers_of(b, paint)) ||
            !replaced_layer(b, paint).empty()) return false;
    }
    for (const BoxId c : tree.children(id))
        if (!paints_only_text(tree, c, paint)) return false;
    return true;
}

// What paint_recursive() needs only while it is at one box is in functions of
// its own that are never inlined: a page can nest 512 boxes, and a host may
// paint it on a thread with a small stack.
#if defined(_MSC_VER)
#define WEVA_OUT_OF_LINE __declspec(noinline)
#else
#define WEVA_OUT_OF_LINE __attribute__((noinline))
#endif

WEVA_OUT_OF_LINE bool replay_tracked(const BoxTree& tree, BoxId id, double x, double y, BoxId canvas_owner,
                                     const PaintState& state, PaintReuse* reuse) {
    PaintReplayInputs inputs{x, y, state.opacity, state.scissor, state.transformed,
                                    state.xform, state.clip, state.filter, canvas_owner,
                                    state.overflow, state.absolute_cb, state.fixed_cb, state.blend};
    inputs.canvas_element = tree.valid(canvas_owner) ? tree[canvas_owner].element : nullptr;
    inputs.absolute_cb_element = tree.valid(state.absolute_cb) ? tree[state.absolute_cb].element : nullptr;
    inputs.fixed_cb_element = tree.valid(state.fixed_cb) ? tree[state.fixed_cb].element : nullptr;
    inputs.text_clip_element = tree.valid(state.text_clip) ? tree[state.text_clip].element : nullptr;
    inputs.text_clip_version = inputs.text_clip_element ? tree[state.text_clip].style->version() : 0;
    inputs.text_clip_area = state.text_clip_area;
    inputs.decorated_by = state.decorated_by;
    return reuse->replay(id, inputs);
}

// Everything a box draws for itself, under its children. What applies to them
// as well, such as a filter, is left in `state`. True for a blurred box, whose
// background and borders are in the one blurred picture.
WEVA_OUT_OF_LINE bool paint_own_box(const BoxTree& tree, BoxId id, const LayoutContext& ctx, double origin_x,
                                    double origin_y, double x, double y, double fs, const Rect& border_box,
                                    const BorderRadii& radii, const PaintContext& paint,
                                    TextureHandle atlas_texture, BoxId canvas_owner, bool decorated,
                                    bool hidden, bool isolated, PaintState& state) {
    const Box& b = tree[id];
    const Transform2D* const xf = state.transformed ? &state.xform : nullptr;
    // `filter`'s colour functions apply to the box and its subtree, composed
    // under any filter already in force; drop-shadow()s paint as outer
    // shadows of the border box.
    std::vector<Shadow> drop_shadows;
    if (decorated && b.style && b.width > 0 && b.height > 0) {
        ColorFilter own;
        if (parse_color_filter(b.style, ctx, fs, &own, &drop_shadows)) {
            auto combined = std::make_shared<ColorFilter>(own);
            if (state.filter) combined->then(*state.filter);
            state.filter = std::move(combined);
        }
    }

    // `filter: blur()`: the box's own paint — background and shape — is
    // rasterized with room around it, blurred, and drawn as one texture; its
    // border and shadows are folded into that (dropped, for now), and its
    // children paint sharp on top.
    const double blur = decorated && b.style ? blur_filter_radius(b.style, ctx, fs) : 0;
    bool blurred = false;
    if (blur > 0 && !hidden && border_box.width > 0 && border_box.height > 0 && paint.backend && id != canvas_owner) {
        ProfileScope prof(&g_paint_profile.filters);
        std::vector<BackgroundLayer> layers = layers_of(b, paint);
        apply_background_attachment(&layers, b, ctx, border_box.x, border_box.y);
        const LinearColor bg = resolve_color(b.style, "background-color");
        if (bg.a > 0 || has_paintable_layer(layers)) {
            const double pad_px = 3 * blur;
            const double full_w = border_box.width + 2 * pad_px, full_h = border_box.height + 2 * pad_px;
            const double scale = std::min(1.0, 1024.0 / std::max(full_w, full_h));
            const int tex_w = std::max(1, static_cast<int>(std::ceil(full_w * scale)));
            const int tex_h = std::max(1, static_cast<int>(std::ceil(full_h * scale)));
            const int pad = static_cast<int>(std::round(pad_px * scale));
            // Blurring is the most expensive thing paint does, so a box whose
            // blurred image has not changed reuses it. See TextureCache.
            std::string key, shared_key;
            TextureHandle tex;
            if (paint.texture_cache && b.style) {
                key = background_key(b.style, bg, border_box.width, border_box.height, radii, fs, blur,
                                     state.filter.get(), &layers, tex_w, tex_h);
                shared_key = shared_background_key("filter", key, layers, ctx);
                append_image_versions(key, layers);
                if (!shared_key.empty()) append_image_versions(shared_key, layers);
                tex = paint.texture_cache->get(key);
            }
            if (!tex) {
                if (g_paint_profile.on) ++g_paint_profile.filter_textures;
                const BorderRadii job_radii = radii;
                const std::shared_ptr<const ColorFilter> job_filter = state.filter;
                // A wide blur is drawn on a coarser grid and resampled; see ReducedBlur.
                const ReducedBlur grid = reduced_blur_grid(tex_w - 2 * pad, tex_h - 2 * pad, blur * scale);
                const int raster_w = grid.reduced ? grid.width() : tex_w;
                const int raster_h = grid.reduced ? grid.height() : tex_h;
                const int raster_pad = grid.reduced ? grid.pad : pad;
                // Resolved here: the job runs off this thread, and resolving parses.
                const std::shared_ptr<const BackgroundPlan> plan = prepare_background_padded(
                    layers, bg, border_box.width, border_box.height, raster_w, raster_h, raster_pad, ctx, fs);
                tex = make_texture(paint, tex_w, tex_h, "filter",
                                   raster_cost(*plan) + blur_cost(raster_w, raster_h, 4) +
                                       (grid.reduced ? upsample_cost(tex_w, tex_h) : 0),
                                   shared_key, [=](std::vector<uint8_t>* rgba) {
                    std::vector<uint8_t> coarse;
                    std::vector<uint8_t>* raster = grid.reduced ? &coarse : rgba;
                    {
                        ProfileScope r(&g_paint_profile.filter_raster);
                        rasterize_background_padded(*plan, raster_w, raster_h, raster_pad, &job_radii, raster);
                    }
                    ProfileScope convolution(&g_paint_profile.filter_blur);
                    blur_rgba(raster, raster_w, raster_h, grid.reduced ? grid.sigma() : blur * scale);
                    if (grid.reduced) upsample_blurred(coarse, grid, tex_w, tex_h, pad, rgba);
                    if (job_filter) filter_rgba(rgba, *job_filter);
                });
                if (paint.texture_cache && !key.empty()) paint.texture_cache->put(key, tex);
                else if (paint.owned_textures) paint.owned_textures->push_back(tex);
            }
            const Rect area(border_box.x - pad_px, border_box.y - pad_px, full_w, full_h);
            Mesh mesh;
            // The blurred image supplies its own soft edge; a feather would
            // only blur an already-blurred boundary.
            tessellate_rect(area, LinearColor::white(), &mesh, false);
            for (Vertex& v : mesh.vertices) {
                v.tex_coord = {static_cast<float>((v.position.x - area.x) / area.width),
                               static_cast<float>((v.position.y - area.y) / area.height)};
            }
            draw_mesh(std::move(mesh), paint.backend, tex, state.opacity, xf, state.clip.get());
            blurred = true;
        }
    }

    std::vector<Shadow> shadows;
    if (decorated && b.style && !hidden && !blurred && b.width > 0 && b.height > 0) {
        shadows = parse_box_shadows(b.style, ctx, fs, resolve_color(b.style, "color"));
        if (!drop_shadows.empty() && !paints_only_text(tree, id, paint)) {
            paint_outer_shadows(drop_shadows, border_box, radii, ctx, fs, paint, state.opacity, xf,
                                state.clip.get(), state.filter.get());
        }
        paint_outer_shadows(shadows, border_box, radii, ctx, fs, paint, state.opacity, xf,
                            state.clip.get(), state.filter.get());
    }

    // `backdrop-filter` (Filter Effects L2 §2): filter everything already
    // painted behind the box, inside its border box, then let the box paint
    // over the result. It goes here — after the shadows, before the background
    // — because the shadows are cast onto the backdrop and the background is
    // the first thing that sits ON the filtered image.
    //
    // This is the only effect the core cannot decompose into triangles, since
    // it reads the destination; see RenderInterface::filter_backdrop. A backend
    // that does not implement it renders the box without its material.
    if (decorated && b.style && !hidden && b.width > 0 && b.height > 0) {
        BackdropEffect effect;
        effect.blur_radius = blur_filter_radius(b.style, ctx, fs, "backdrop-filter");
        ColorFilter cf;
        std::vector<Shadow> ignored;   // drop-shadow() in a backdrop-filter is not painted
        if (parse_color_filter(b.style, ctx, fs, &cf, &ignored, "backdrop-filter")) {
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c) effect.color.m[r][c] = cf.m[r][c];
                effect.color.add[r] = cf.add[r];
            }
            effect.color.alpha = cf.alpha;
        }
        const bool has_backdrop = effect.blur_radius > 0 || !effect.color.is_identity();
        effect.source_parent = isolated;
        if (has_backdrop && effect.color.alpha > 0) {
            // The shape is emitted TRANSPARENT on purpose. It is a region, not
            // something to paint, and a host that does not know this draw kind
            // will hand it to its rasterizer like any other: transparent, that
            // draws nothing, which is the degradation the interface promises.
            // Opaque, it painted 20 white rectangles over glass.
            //
            // Tessellated opaque and cleared afterwards, because the
            // tessellator declines to build a mesh for an invisible fill —
            // which is right for a fill and would leave this with no shape.
            // No coverage ramp: this is a REGION, and a backend reads its
            // coverage from where the triangles land rather than from their
            // alpha. A ramp would only push the filter half a pixel past the
            // border box.
            Mesh shape;
            tessellate_rounded_rect(border_box, radii, LinearColor::white(), &shape, 8, false);
            for (Vertex& v : shape.vertices) v.color = LinearColor::transparent();
            filter_backdrop(std::move(shape), paint.backend, effect, xf, state.clip.get());
        }
    }

    // A box whose background went onto the canvas (§14.2) does not paint it
    // again; a box with gradient layers paints them as one texture and only
    // its border through the mesh; one that clips its background to its text
    // paints it through the glyphs instead (see the text branch).
    const bool clip_text = decorated && b.style && clips_background_to_text(b.style);
    if (clip_text) {
        state.text_clip = id;
        state.text_clip_area = border_box;
    }
    if (b.kind == BoxKind::Block && b.style) {
        // An inline-block, a float and an absolute box are not reached from
        // outside (CSS Text Decoration 3, 2.1).
        if (state.decorated_by && !takes_decoration(b)) state.decorated_by = nullptr;
        if (decoration_flags_of(b.style))
            state.decorated_by = std::make_shared<const DecoratingBlock>(DecoratingBlock{b.style, b.style->version(), state.decorated_by});
    }
    bool background_done = id == canvas_owner || !decorated || hidden || blurred || clip_text;
    if (!background_done && b.style && b.width > 0 && b.height > 0) {
        std::vector<BackgroundLayer> layers = layers_of(b, paint);
        apply_background_attachment(&layers, b, ctx, border_box.x, border_box.y);
        if (has_paintable_layer(layers)) {
            background_done = paint_layered_background(
                layers, resolve_color(b.style, "background-color"), border_box, radii, ctx, fs, paint,
                state.opacity, xf, state.clip.get(), state.filter.get(), b.style);
        }
    }

    const std::vector<BackgroundLayer> replaced =
        decorated && !hidden && !blurred && b.width > 0 && b.height > 0
            ? replaced_layer(b, paint) : std::vector<BackgroundLayer>{};
    if (!replaced.empty() && !background_done) {
        // Solid colours have no paintable layer, so the ordinary decoration
        // pass below has not drawn them yet. Replaced content must sit above
        // that fill, including when its transparent pixels reveal the colour.
        Mesh background;
        tessellate_rounded_rect(border_box, radii,
                               resolve_color(b.style, "background-color"), &background);
        draw_mesh(std::move(background), paint.backend, {}, state.opacity, xf,
                  state.clip.get(), state.filter.get());
        background_done = true;
    }

    // A border image, which replaces the border drawn below.
    const bool border_image_drawn =
        decorated && !hidden && !blurred && !collapsed_table_part(b) && b.width > 0 && b.height > 0 &&
        paint_border_image(b, border_box, ctx, fs, paint, state.opacity, xf, state.clip.get(),
                           state.filter.get());

    // The <img>'s own content. Above the background, below the border, and
    // inside the CONTENT box rather than the border box -- padding on an
    // image insets the picture, it does not scale it.
    if (decorated && !hidden && !blurred && b.width > 0 && b.height > 0) {
        if (!replaced.empty()) {
            const double inset_l = b.border_left + b.padding_left;
            const double inset_t = b.border_top + b.padding_top;
            const Rect content_box(
                x + inset_l, y + inset_t,
                std::max(0.0, b.width - inset_l - b.border_right - b.padding_right),
                std::max(0.0, b.height - inset_t - b.border_bottom - b.padding_bottom));
            if (content_box.width > 0 && content_box.height > 0) {
                paint_layered_background(replaced, LinearColor::transparent(), content_box,
                                         BorderRadii::zero(), ctx, fs, paint, state.opacity, xf,
                                         state.clip.get(), state.filter.get(), nullptr, &replaced.front());
            }
        }
    }

    if (decorated && !hidden && !blurred) {
        // A plain rounded box -- a background colour, a radius, no border --
        // is offered to the backend as a SHAPE as well as triangles. It is the
        // commonest thing in any document, and a backend that can evaluate a
        // rounded box per pixel gets exact coverage from it instead of the
        // half-pixel ramp, off two triangles rather than a fan and a ring.
        //
        // Only where the geometry is the whole story: a transform or a clip
        // means the triangles have been moved or cut and the description no
        // longer matches them, so those keep the mesh. (Passing the transform
        // through is what would let a backend beat the mesh under rotation
        // too, which the ramp cannot antialias at all.)
        const LinearColor bg_color =
            b.style ? resolve_color(b.style, "background-color") : LinearColor::transparent();
        const bool no_border = b.border_top <= 0 && b.border_right <= 0 &&
                               b.border_bottom <= 0 && b.border_left <= 0;
        if (!background_done && no_border && !xf && !state.clip && bg_color.a > 0 &&
            !radii.is_zero() && b.width > 0 && b.height > 0) {
            LinearColor c = bg_color;
            c.a *= static_cast<float>(std::max(0.0, state.opacity));
            if (state.filter) c = filter_color(c, *state.filter);
            RoundedRect shape;
            shape.x = border_box.x;
            shape.y = border_box.y;
            shape.width = border_box.width;
            shape.height = border_box.height;
            const BorderRadii cr = clamp_radii_to_rect(radii, b.width, b.height);
            const CornerRadius corners[4] = {cr.top_left, cr.top_right, cr.bottom_right,
                                             cr.bottom_left};
            for (int i = 0; i < 4; ++i) {
                shape.radii[i][0] = corners[i].x_radius;
                shape.radii[i][1] = corners[i].y_radius;
            }
            shape.color = c;
            Mesh fallback;
            tessellate_rounded_rect(border_box, radii, c, &fallback);
            paint.backend->render_rounded_rect_owned(shape, std::move(fallback.vertices), std::move(fallback.indices));
            background_done = true;
        }

        Mesh mesh;
        paint_resolved_decorations(b, border_box, radii, bg_color, &mesh, !background_done, border_image_drawn,
                                   xf || !state.scissor ? nullptr : &*state.scissor);
        {
            ProfileScope decoration_draw(&g_paint_profile.decoration_draw);
            draw_mesh(std::move(mesh), paint.backend, {}, state.opacity, xf, state.clip.get(), state.filter.get());
        }
        // Outside the border box, and taking no layout space -- so it is drawn
        // from this box's own geometry, over its border.
        paint_outline(b, x, y, ctx, radii, paint, state.opacity, xf, state.clip.get(),
                      state.filter.get());
        if (!shadows.empty()) {
            const Rect padding_box(border_box.x + b.border_left, border_box.y + b.border_top,
                                   border_box.width - b.border_left - b.border_right,
                                   border_box.height - b.border_top - b.border_bottom);
            if (padding_box.width > 0 && padding_box.height > 0) {
                paint_inset_shadows(shadows, padding_box,
                                    inset_radii(radii, b.border_top, b.border_right, b.border_bottom,
                                                b.border_left),
                                    paint.backend, state.opacity, xf, state.clip.get(), state.filter.get());
            }
        }
    }

    // A control's UA drawing — value / placeholder / chosen option text,
    // check and radio marks, the range rail, the select caret — sits on its
    // own box, under its children (a <textarea>'s text).
    if (decorated && !hidden && paint.backend && is_form_control(b) && b.width > 0 &&
        b.height > 0) {
        paint_form_control(b, ctx, x, y, fs, paint, atlas_texture, state, xf);
    }
    if (decorated && !hidden && paint.backend && paint.active_option && b.element == paint.active_option &&
        b.width > 2 && b.height > 2) {
        // The keyboard row can differ from selectedness under Ctrl+arrows.
        // Draw inside the row so overflow clipping retains the entire cue.
        const auto color = resolve_color(b.style, "color");
        Mesh ring;
        tessellate_rect(Rect(x + 1, y + 1, b.width - 2, 1), color, &ring, false);
        tessellate_rect(Rect(x + 1, y + b.height - 2, b.width - 2, 1), color, &ring, false);
        tessellate_rect(Rect(x + 1, y + 2, 1, b.height - 4), color, &ring, false);
        tessellate_rect(Rect(x + b.width - 2, y + 2, 1, b.height - 4), color, &ring, false);
        draw_mesh(std::move(ring), paint.backend, {}, state.opacity, xf, state.clip.get(), state.filter.get());
    }

    // The selection band uses the run's source mapping, including styled
    // display buffers that no longer view the editable value directly. Not
    // on a vertical run: the band is a horizontal advance, which would land
    // as a sliver across the column.
    if (b.kind == BoxKind::Text && !b.vertical_text && !b.text.empty() && !hidden && paint.font && paint.atlas &&
        (paint.caret.selection_to > paint.caret.selection_from ||
         paint.caret.composition_to > paint.caret.composition_from) && !paint.caret.source.empty()) {
        const auto source_at = text_source_offset(b, paint.caret.source);
        if (source_at &&
            owner_element(tree, id) == paint.caret.element) {
            const size_t off = *source_at;
            const size_t from = source_to_display(b, paint.caret.selection_from > off ? paint.caret.selection_from - off : 0);
            const size_t to = source_to_display(b, paint.caret.selection_to > off ? paint.caret.selection_to - off : 0);
            paint_selection_band(b, x, y, from, to, resolve_color(b.style, "color"), paint,
                                 face_for_run(b, ctx, paint),
                                 letter_spacing_of(b.style, ctx, b.font_size) +
                                     b.justify_letter_spacing,
                                 paint.backend, state.opacity, xf, state.clip.get(),
                                 state.filter.get());
            const size_t composition_from = source_to_display(b, paint.caret.composition_from > off ? paint.caret.composition_from - off : 0);
            const size_t composition_to = source_to_display(b, paint.caret.composition_to > off ? paint.caret.composition_to - off : 0);
            paint_selection_band(b, x, y, composition_from, composition_to, resolve_color(b.style, "color"), paint,
                                 face_for_run(b, ctx, paint),
                                 letter_spacing_of(b.style, ctx, b.font_size) + b.justify_letter_spacing,
                                 paint.backend, state.opacity, xf, state.clip.get(), state.filter.get(), true);
        }
    }

    // A run in a vertical writing mode (writing_mode.h): the line was laid
    // out on its side, so its glyphs are built along a horizontal pen and
    // turned a quarter turn clockwise into the line's physical rect. The
    // line's over side is its right edge in both vertical modes (Writing
    // Modes §6.1), so the rotated baseline -- measured from the line's
    // rotated top -- is measured from that edge. Shadows offset physically
    // after the turn. Decorations, selection and the caret are not drawn
    // on a vertical run.
    if (b.kind == BoxKind::Text && b.vertical_text && !b.preserved_tab && !b.text.empty() &&
        paint.font && paint.atlas && !hidden) {
        const BoxId line = b.parent;
        const bool in_line = line != kNoBox && tree[line].kind == BoxKind::Line;
        const double line_right = in_line ? origin_x + tree[line].width : x + b.width;
        const double rotated_baseline = in_line ? tree[line].baseline : b.width;
        const double spacing =
            letter_spacing_of(b.style, ctx, b.font_size) + b.justify_letter_spacing;
        const LinearColor text_color = resolve_color(b.style, "color");
        const FaceHandle run_face = face_for_run(b, ctx, paint);
        const auto turn = [&](Mesh* m, double dx, double dy) {
            for (Vertex& v : m->vertices) {
                const double along = v.position.x, across = v.position.y;
                v.position.x = static_cast<float>(line_right - across + dx);
                v.position.y = static_cast<float>(y + along + dy);
            }
        };
        for (const Shadow& sh : parse_text_shadows(b.style, ctx, b.font_size, text_color)) {
            if (sh.blur <= 0) {
                Mesh shadow;
                build_text_geometry(b.text, 0, rotated_baseline, b.font_size, sh.color, paint,
                                    &shadow, spacing, &run_face);
                turn(&shadow, sh.x, sh.y);
                draw_mesh(std::move(shadow), paint.backend, atlas_texture, state.opacity, xf, state.clip.get(), state.filter.get());
                continue;
            }
            // A 5x5 Gaussian kernel of glyph copies: each copy's alpha is its
            // share of the remaining coverage, so the centre sums to the
            // shadow's own alpha rather than saturating.
            const double sigma = sh.blur * 0.5;
            double weights[5][5];
            double total = 0;
            for (int i = -2; i <= 2; ++i) {
                for (int j = -2; j <= 2; ++j) {
                    weights[i + 2][j + 2] = std::exp(-(i * i + j * j) / 2.0);
                    total += weights[i + 2][j + 2];
                }
            }
            for (int i = -2; i <= 2; ++i) {
                for (int j = -2; j <= 2; ++j) {
                    LinearColor c = sh.color;
                    c.a = static_cast<float>(sh.color.a * weights[i + 2][j + 2] / total * 1.6);
                    if (c.a > 1) c.a = 1;
                    Mesh shadow;
                    build_text_geometry(b.text, 0, rotated_baseline, b.font_size, c, paint, &shadow,
                                        spacing, &run_face);
                    turn(&shadow, sh.x + i * sigma, sh.y + j * sigma);
                    draw_mesh(std::move(shadow), paint.backend, atlas_texture, state.opacity, xf, state.clip.get(), state.filter.get());
                }
            }
        }
        Mesh text;
        std::vector<uint32_t> color_quads;
        build_text_geometry(b.text, 0, rotated_baseline, b.font_size, text_color, paint, &text,
                            spacing, &run_face, nullptr, &color_quads);
        turn(&text, 0, 0);
        draw_glyphs(std::move(text), color_quads, paint, atlas_texture, state, xf, state.clip.get());
    }

    // A text run's own y is its top; the baseline is where the glyphs sit, and
    // the line box put it there.
    if (b.kind == BoxKind::Text && !b.vertical_text && !b.preserved_tab && !b.text.empty() &&
        paint.font && paint.atlas && !hidden) {
        const BoxId line = b.parent;
        const double baseline =
            line != kNoBox && tree[line].kind == BoxKind::Line ? origin_y + tree[line].baseline
                                                               : y + b.height;
        const double spacing =
            letter_spacing_of(b.style, ctx, b.font_size) + b.justify_letter_spacing;
        const LinearColor text_color = resolve_color(b.style, "color");
        const FaceHandle run_face = face_for_run(b, ctx, paint);
        // text-shadow first, under the glyphs: the offset run in the shadow
        // colour, blurred with sigma = blur / 2.
        for (const Shadow& sh : parse_text_shadows(b.style, ctx, b.font_size, text_color)) {
            if (sh.blur <= 0) {
                Mesh shadow;
                build_text_geometry(b.text, x + sh.x, baseline + sh.y, b.font_size, sh.color, paint,
                                    &shadow, spacing, &run_face, xf, nullptr, line_offset_of(tree, b));
                draw_mesh(std::move(shadow), paint.backend, atlas_texture, state.opacity, xf, state.clip.get(), state.filter.get());
                continue;
            }
            paint_blurred_text_shadow(b.text, x, baseline, b.font_size, spacing, run_face, sh, paint,
                                      state.opacity, xf, state.clip.get(), state.filter.get());
        }
        Mesh text;
        std::vector<uint32_t> color_quads;
        build_text_geometry(b.text, x, baseline, b.font_size, text_color, paint, &text, spacing,
                            &run_face, xf, &color_quads, line_offset_of(tree, b));
        // `background-clip: text`: the glyphs show the background of the
        // element that asks for it, which may be any ancestor. An inline one
        // is a fragment beside the run on its line, not a box around it.
        BoxId clip_owner = state.text_clip;
        Rect clip_area = state.text_clip_area;
        const bool on_line = line != kNoBox && tree[line].kind == BoxKind::Line;
        for (const ComputedStyle* s = on_line ? b.style : nullptr; s && s != tree[line].style; s = s->inherit_parent()) {
            if (!clips_background_to_text(s)) continue;
            for (const BoxId c : tree.children(line)) {
                const Box& fragment = tree[c];
                if (fragment.kind != BoxKind::Inline || fragment.style != s) continue;
                clip_owner = c;
                clip_area = Rect(origin_x + fragment.x, origin_y + fragment.y, fragment.width, fragment.height);
            }
            break;
        }
        if (clip_owner != kNoBox && text_color.a < 1)
            color_text_from_background(tree, clip_owner, clip_area, text_color, ctx, paint, &text);
        // Rules lie under the glyphs, a line-through strikes them.
        paint_run_decorations(tree, b, x, baseline, false, ctx, state, paint, xf);
        // The handle from the single up-front upload, never a fresh one: see
        // prepare_glyphs.
        draw_glyphs(std::move(text), color_quads, paint, atlas_texture, state, xf, state.clip.get());
        paint_run_decorations(tree, b, x, baseline, true, ctx, state, paint, xf);
    }

    // A preserved tab has no glyph ink, but text decoration spans its advance.
    if (b.kind == BoxKind::Text && !b.vertical_text && b.preserved_tab && !hidden && paint.font && paint.atlas) {
        const BoxId line = b.parent;
        const double baseline = line != kNoBox && tree[line].kind == BoxKind::Line
            ? origin_y + tree[line].baseline : y + b.height;
        paint_run_decorations(tree, b, x, baseline, false, ctx, state, paint, xf);
        paint_run_decorations(tree, b, x, baseline, true, ctx, state, paint, xf);
    }

    // The caret, in the run that was found to hold it. Which run, and how far
    // into it, was settled after layout: paint cannot work that out per run
    // without missing the cursor at a line end, where the newline belongs to
    // no run at all.
    // Not on a vertical run either: the caret is placed by a horizontal
    // advance, and a bar at the wrong spot is worse than none.
    if (b.kind == BoxKind::Text && !b.vertical_text && id == paint.caret.run && paint.caret.visible &&
        !hidden && paint.font && paint.atlas) {
        const LinearColor caret_color = caret_color_of(b.style);
        const FaceHandle caret_face = face_for_run(b, ctx, paint);
        const double caret_spacing =
            letter_spacing_of(b.style, ctx, b.font_size) + b.justify_letter_spacing;
        const double advance = measured_width(b.text.substr(0, std::min(paint.caret.run_offset, b.text.size())),
                                           b, caret_color, paint, caret_face, caret_spacing);
        Mesh bar;
        tessellate_rect(Rect(x + advance, y, 1.0, b.height > 0 ? b.height : b.font_size),
                        caret_color, &bar, false);
        draw_mesh(std::move(bar), paint.backend, {}, state.opacity, xf, state.clip.get(), state.filter.get());
    }
    return blurred;
}

// Clips what comes after to the padding box of a box that asks for it.
WEVA_OUT_OF_LINE void clip_children_of(const Box& b, BoxId id, double x, double y, const BorderRadii& radii,
                                       const PaintContext& paint, PaintState& state) {
    const Transform2D* const xf = state.transformed ? &state.xform : nullptr;
    const double px0 = x + b.border_left, py0 = y + b.border_top;
    const double px1 = x + b.width - b.border_right, py1 = y + b.height - b.border_bottom;
    double cx0 = px0, cy0 = py0, cx1 = px1, cy1 = py1;
    if (xf) {
        // The scissor follows the transform as the bounding box of the
        // transformed padding box: exact for translation and scale. A
        // box turned or skewed off the axes is cut geometrically below.
        const double xs[4] = {px0, px1, px1, px0}, ys[4] = {py0, py0, py1, py1};
        cx0 = cy0 = 1e300;
        cx1 = cy1 = -1e300;
        for (int k = 0; k < 4; ++k) {
            double tx = 0, ty = 0;
            xf->apply(xs[k], ys[k], &tx, &ty);
            cx0 = std::min(cx0, tx); cy0 = std::min(cy0, ty);
            cx1 = std::max(cx1, tx); cy1 = std::max(cy1, ty);
        }
    }
    Recti r{static_cast<int>(std::floor(cx0)), static_cast<int>(std::floor(cy0)),
            std::max(0, static_cast<int>(std::ceil(cx1)) - static_cast<int>(std::floor(cx0))),
            std::max(0, static_cast<int>(std::ceil(cy1)) - static_cast<int>(std::floor(cy0)))};
    state.overflow = std::make_shared<OverflowClip>(OverflowClip{id, r, b.scroll_x, b.scroll_y, state.overflow, b.element});
    if (state.scissor) r = intersect(*state.scissor, r);
    state.scissor = r;
    paint.backend->set_scissor(&r);
    // A rounded scroller clips to its rounded padding box (§11.1.1 with
    // Backgrounds §5.3): the corners are cut geometrically, since the
    // scissor is only the bounding rectangle.
    const bool slanted = xf && std::fabs(xf->a) + std::fabs(xf->d) > 1e-5 &&
                         std::fabs(xf->b) + std::fabs(xf->c) > 1e-5;
    const BorderRadii inner =
        inset_radii(clamp_radii_to_rect(radii, b.width, b.height), b.border_top, b.border_right, b.border_bottom, b.border_left);
    if (slanted || !inner.top_left.is_zero() || !inner.top_right.is_zero() ||
        !inner.bottom_right.is_zero() || !inner.bottom_left.is_zero()) {
        push_clip(&state, rounded_rect_outline(Rect(px0, py0, px1 - px0, py1 - py0), inner), id, b.element);
    }
}

void paint_recursive(const BoxTree& tree, BoxId id, const LayoutContext& ctx, double origin_x,
                     double origin_y, const PaintContext& paint, TextureHandle atlas_texture,
                     BoxId canvas_owner, PaintState state, BoxPart part = BoxPart::Whole,
                     bool apart = false, PaintLayers* layers = nullptr) {
    const Box& b = tree[id];
    struct RestoreScissor {
        RenderInterface* backend;
        std::optional<Recti> before;
        bool changed = false;
        ~RestoreScissor() { if (changed && backend) backend->set_scissor(before ? &*before : nullptr); }
    } restore_scissor{paint.backend, state.scissor};
    if (state.overflow && (b.position == PositionType::Absolute || b.position == PositionType::Fixed)) {
        const BoxId cb = (b.position == PositionType::Absolute
            ? resolve_absolute_containing_block(tree, id, ctx) : resolve_fixed_containing_block(tree, id, ctx)).box;
        double scroll_x = 0, scroll_y = 0;
        auto overflow = applicable_overflow(tree, cb, state.overflow, &scroll_x, &scroll_y);
        if (overflow != state.overflow) {
            origin_x += scroll_x; origin_y += scroll_y;
            state.overflow = std::move(overflow);
            state.scissor.reset();
            for (auto node = state.overflow; node; node = node->parent)
                state.scissor = state.scissor ? intersect(*state.scissor, node->rect) : node->rect;
            state.clip = applicable_clip_polygons(tree, cb, state.clip);
            restore_scissor.changed = true;
            if (paint.backend) paint.backend->set_scissor(state.scissor ? &*state.scissor : nullptr);
        }
    }
    const bool lifted_below = b.has_layers || b.negative_below;
    // A sticky box is drawn where the sticky pass pinned it; its natural
    // position stays in the tree.
    const double x = origin_x + b.x + b.sticky_offset_x;
    const double y = origin_y + b.y + b.sticky_offset_y;
    // What a box draws is one run of the draw list only while its layers are
    // drawn with it.
    PaintReuse* const reuse = part == BoxPart::Whole && !layers && !(apart && lifted_below) ? paint.reuse : nullptr;
    if (reuse) {
        if (reuse->tracks_inputs(id) ? replay_tracked(tree, id, x, y, canvas_owner, state, reuse) : reuse->replay(id)) return;
    }
    struct Capture {
        PaintReuse* reuse;
        BoxId id;
        Capture(PaintReuse* r, BoxId b) : reuse(r), id(b) { if (reuse) reuse->begin_box(id); }
        ~Capture() { if (reuse) reuse->end_box(id); }
    } capture(reuse, id);

    // Nothing this box or anything under it can paint reaches the clip it is
    // inside, so the whole subtree is skipped here rather than walked and
    // thrown away a mesh at a time.
    //
    // This is what makes a long list cheap. The clip already rejected the
    // meshes, but building them cost 2 microseconds a box -- so scrolling a
    // 2,000-row list, 46,000 boxes to show twenty of them, took 100 ms a frame.
    // The rectangle comes from compute_visual_overflow, which stops the union
    // at a clipping box so a scroll never invalidates it. It is in the
    // parent's coordinates, so under a transform it says nothing about the
    // screen; the geometry clip deals with those.
    if ((state.scissor || state.clip) && !state.transformed && b.subtree_known && (!b.ink.empty() || b.first_child == kNoBox)) {
        const bool blank = b.ink.empty();   // at most letters squeezed to no width
        const double cx0 = x + (blank ? 0 : b.ink.x0) - kGlyphLean;
        const double cy0 = y + (blank ? 0 : b.ink.y0) - kGlyphLean;
        const double cx1 = x + (blank ? b.width : b.ink.x1) + kGlyphLean;
        const double cy1 = y + (blank ? b.height : b.ink.y1) + kGlyphLean;
        // The scissor first, because a plain rectangular scroller is ONLY a
        // scissor -- the ClipNode chain is pushed for rounded corners, so a
        // test that looked at the clip alone never fired for the ordinary
        // case, which is the one that matters.
        if (state.scissor) {
            const Recti& r = *state.scissor;
            // An empty one, where a scroller is out of the view of another,
            // shows nothing at all.
            if ((r.width <= 0 || r.height <= 0 || cx1 < r.x || cx0 > r.x + r.width || cy1 < r.y || cy0 > r.y + r.height) &&
                !subtree_has_overflow_escape(tree, id)) return;
        }
        for (const ClipNode* n = state.clip.get(); n; n = n->parent.get()) {
            if (!n->intersects_box(cx0, cy0, cx1, cy1) && !subtree_has_overflow_escape(tree, id)) return;
        }
    }

    // Line boxes carry their container's style for inline layout's sake and
    // anonymous boxes are not elements: neither has a background or border of
    // its own to paint. Painting a line box with its <th>'s background drew a
    // bar behind every header's text.
    const bool decorated = b.kind != BoxKind::Line && b.kind != BoxKind::AnonymousBlock &&
                           b.kind != BoxKind::AnonymousInline && b.kind != BoxKind::Text;
    const auto containing_blocks = containing_block_kinds(b);
    if (containing_blocks.absolute) state.absolute_cb = id;
    if (containing_blocks.fixed) state.fixed_cb = id;
    const double own_opacity = decorated && b.style ? resolve_opacity(b.style) : 1.0;
    // Group opacity cannot be undone by a descendant. Keep layout and hit
    // testing intact, but do not rasterize gradients, glyphs or shadows whose
    // final alpha is zero. Capture an empty subtree so a later opacity change
    // invalidates/repaints it through the normal retained-paint path.
    if (own_opacity <= 0) return;
    // `mix-blend-mode`: told to the backend once per box, and again when the
    // box's subtree is done, so a sibling painted after it is back to the
    // parent's mode.
    const BlendMode inherited_blend = state.blend;
    if (decorated && b.style) {
        const BlendMode own = blend_mode_of(get(b.style, WEVA_PROP("mix-blend-mode")));
        if (own != BlendMode::Normal) state.blend = own;
    }
    // A group's surface starts out empty, so a draw in it has nothing of the
    // page to mix with. Where a mode is in effect each draw fades by itself.
    const bool isolated = own_opacity < 1.0 && state.blend == BlendMode::Normal && !paints_apart(tree, b, ctx);
    if (!isolated) state.opacity *= own_opacity;
    struct OpacityGroupScope {
        RenderInterface* backend;
        ~OpacityGroupScope() { if (backend) backend->end_opacity_group(); }
    } opacity_group{isolated ? paint.backend : nullptr};
    if (opacity_group.backend) opacity_group.backend->begin_opacity_group(static_cast<float>(own_opacity));
    struct RestoreBlend {
        RenderInterface* backend;
        BlendMode before;
        ~RestoreBlend() { if (backend) backend->set_blend_mode(before); }
    } restore_blend{paint.backend, inherited_blend};
    if (paint.backend) paint.backend->set_blend_mode(state.blend);
    // `visibility: hidden` paints nothing of the box itself; its children
    // inherit the value and paint nothing either unless they override it.
    static const int kVisibility = CssPropertyRegistry::instance().id_of("visibility");
    const bool hidden = layers || part == BoxPart::Content || part == BoxPart::Scrollbars ||
                        (b.style && b.style->get(kVisibility) == "hidden");

    const BoxId parent = b.parent;
    const ComputedStyle* ps = parent == kNoBox ? nullptr : tree[parent].style;
    const double fs = b.style ? font_size_px(b.style, ps, ctx) : ctx.root_font_size_px;
    Rect border_box(x, y, b.width, b.height);
    if (b.display == DisplayKind::Table || b.display == DisplayKind::InlineTable) {
        double top_captions = 0, bottom_captions = 0;
        for (BoxId child : tree.children(id)) {
            const Box& caption = tree[child];
            if (caption.display != DisplayKind::TableCaption) continue;
            const double extent = caption.margin_top + caption.height + caption.margin_bottom;
            if (get(caption.style, WEVA_PROP("caption-side")) == "bottom") bottom_captions += extent;
            else top_captions += extent;
        }
        // Layout retains the wrapper (including captions) for flow and input.
        // The table's own background and border decorate only its grid frame.
        border_box.y += top_captions;
        border_box.height = std::max(0.0, border_box.height - top_captions - bottom_captions);
    }
    const BorderRadii radii =
        decorated && b.style ? resolve_border_radii(b.style, border_box.width, border_box.height, ctx, fs)
                             : BorderRadii::zero();

    // A transform applies to the box and everything in it, about its origin
    // in the box, in the frame its ancestors' transforms already set.
    if (decorated && b.style && b.width > 0 && b.height > 0) {
        Transform2D local;
        if (parse_transform(b.style, ctx, fs, b.width, b.height, &local)) {
            const Transform2D about_box =
                Transform2D::translate(static_cast<float>(-x), static_cast<float>(-y))
                    .multiply(local)
                    .multiply(Transform2D::translate(static_cast<float>(x), static_cast<float>(y)));
            state.xform = state.transformed ? about_box.multiply(state.xform) : about_box;
            state.transformed = true;
        }
    }
    const Transform2D* xf = state.transformed ? &state.xform : nullptr;

    // `clip-path` clips the box's own paint and everything below it.
    if (decorated && b.style) {
        std::vector<ClipPoint> poly;
        if (parse_clip_path(b.style, ctx, fs, border_box, &poly)) {
            if (poly.size() < 3) return;
            push_clip(&state, std::move(poly));
        }
    }

    const bool blurred = paint_own_box(tree, id, ctx, origin_x, origin_y, x, y, fs, border_box, radii, paint, atlas_texture,
                                       canvas_owner, decorated, hidden, isolated, state);

    // `overflow` other than visible clips the children to the padding box
    // (§11.1.1) — a rectangle for now: the corners of a rounded scroller are
    // not rounded off.
    const auto* table_segments = (b.display == DisplayKind::Table || b.display == DisplayKind::InlineTable)
        ? tree.table_borders(id) : nullptr;
    std::optional<PaintState> table_border_state;
    if (table_segments) table_border_state = state;
    const std::optional<Recti> outer_scissor = state.scissor;
    if (decorated && b.style && clips_children(b.style)) clip_children_of(b, id, x, y, radii, paint, state);

    // CSS 2.1 Appendix E: layers with a negative z-index, then the flow in tree
    // order, then the other layers by z-index and tree order. Mostly each
    // child can be painted with everything under it and only the children need
    // sorting. A box where that goes wrong (Box::layers_cross) collects the
    // layers below it first and paints them itself. Going under a background
    // is up to the stacking context; anything else is put right where it
    // happens, so that boxes further up keep their retained draws.
    //
    // Shared with HIT TESTING, which has to agree with it: the two had
    // separate implementations and disagreed, so a positioned element drawn on
    // top of a later sibling could not be clicked.
    const double child_x = x - b.scroll_x, child_y = y - b.scroll_y;
    PaintLayers own_layers;
    const bool sorts = !layers && !apart && part != BoxPart::Own && lifted_below && (b.layers_cross || table_segments);
    if (layers || sorts) {
        PaintLayers& into = layers ? *layers : own_layers;
        std::vector<PaintLayer>& items = into.items;
        const PaintState* kept = nullptr;
        const auto lift = [&](BoxId c, const StackingLayer& at, BoxPart what) {
            if (!kept) kept = sorts ? &state : &into.states.emplace_front(state);
            items.push_back(PaintLayer{{at, 2 * items.size()}, what, c, child_x, child_y, kept});
        };
        for (const BoxId c : ChildPaintOrder(tree, id, ChildPaintOrder::Flow)) {
            const Box& child = tree[c];
            const StackingLayer at = stacking_layer(tree, c);
            if (at.layer) lift(c, at, at.z >= 0 && inner_table_part(child) ? BoxPart::Content : BoxPart::Whole);
            if (at.isolates || !(child.has_layers || child.negative_below)) continue;
            const size_t bars = items.size();
            const bool clips = clips_overflow(child);
            if (clips) lift(c, {}, BoxPart::Scrollbars);
            paint_recursive(tree, c, ctx, child_x, child_y, paint, atlas_texture, canvas_owner, state, BoxPart::Whole, true, &into);
            if (!clips) continue;
            for (size_t i = bars; i < items.size(); ++i) items[bars].at.z = std::max(items[bars].at.z, items[i].at.z);
            items[bars].sequence = 2 * items.size() - 1;   // right after the last of them
        }
        if (layers) return;
        std::sort(items.begin(), items.end());
    }
    const auto paint_own_layers = [&](bool behind) {
        if (own_layers.items.empty()) return;
        for (const PaintLayer& l : own_layers.items) {
            if ((l.at.z < 0) != behind) continue;
            if (paint.backend) paint.backend->set_scissor(l.state->scissor ? &*l.state->scissor : nullptr);
            paint_recursive(tree, l.id, ctx, l.origin_x, l.origin_y, paint, atlas_texture, canvas_owner, *l.state, l.part, !l.at.isolates);
        }
        if (paint.backend) paint.backend->set_scissor(state.scissor ? &*state.scissor : nullptr);
    };
    paint_own_layers(true);
    const auto paint_child = [&](BoxId c) {
        if (const auto child_part = part_in_flow(tree, c, part, apart || sorts))
            paint_recursive(tree, c, ctx, child_x, child_y, paint, atlas_texture, canvas_owner, state, *child_part, apart || sorts);
    };
    if (part == BoxPart::Scrollbars) {
        // Nothing in the flow.
    } else if (apart || sorts) {
        for (const BoxId c : ChildPaintOrder(tree, id, ChildPaintOrder::Flow)) paint_child(c);
    } else {
        for (const BoxId c : ChildPaintOrder(tree, id)) paint_child(c);
    }

    if (!hidden && !blurred && paint.backend && table_segments) {
        paint.backend->set_scissor(outer_scissor ? &*outer_scissor : nullptr);
        paint_table_borders(*table_segments, x, y, paint, *table_border_state, xf);
        paint.backend->set_scissor(state.scissor ? &*state.scissor : nullptr);
    }
    paint_own_layers(false);

    // The scrollbars, over the content and inside the container's own clip:
    // a list you can scroll with no bar on it gives no sign that there is more
    // of it, which reads as a list that is simply cut off.
    if ((part == BoxPart::Scrollbars || (part == BoxPart::Whole && !(apart && lifted_below))) &&
        decorated && b.style && clips_children(b.style)) {
        for (const bool vertical : {false, true}) {
            const Scrollbar bar = scrollbar_of(tree, id, vertical, x, y);
            if (!bar.visible) continue;
            if (bar.track_color.a > 0) {
                fill_rounded(bar.track, 0, bar.track_color, paint.backend, state.opacity, xf,
                             state.clip.get(), state.filter.get());
            }
            fill_rounded(bar.thumb, bar.radius, bar.thumb_color, paint.backend, state.opacity, xf,
                         state.clip.get(), state.filter.get());
        }
    }

    if (state.scissor.has_value() != outer_scissor.has_value() ||
        (state.scissor && outer_scissor &&
         (state.scissor->x != outer_scissor->x || state.scissor->y != outer_scissor->y ||
          state.scissor->width != outer_scissor->width ||
          state.scissor->height != outer_scissor->height))) {
        paint.backend->set_scissor(outer_scissor ? &*outer_scissor : nullptr);
    }
}

BoxId child_element(const BoxTree& tree, BoxId parent, std::string_view tag) {
    if (parent == kNoBox) return kNoBox;
    for (BoxId c : tree.children(parent)) {
        const Box& b = tree[c];
        if (b.kind == BoxKind::Block && b.element && b.element->tag_name() == tag) return c;
    }
    return kNoBox;
}

bool has_background(const Box& b, const PaintContext& paint) {
    if (!b.style) return false;
    if (resolve_color(b.style, "background-color").a > 0) return true;
    return has_paintable_layer(layers_of(b, paint));
}

// CSS 2.1 §14.2: the root element's background covers the whole canvas; when
// the root has none, the body's is used instead and the body paints none of
// its own. Returns the box whose background was taken.
BoxId paint_canvas(const BoxTree& tree, BoxId root, const LayoutContext& ctx,
                   const PaintContext& paint) {
    BoxId html = child_element(tree, root, "html");
    if (html == kNoBox && tree[root].element && tree[root].element->tag_name() == "html") html = root;
    const BoxId body = child_element(tree, html, "body");
    BoxId owner = kNoBox;
    if (html != kNoBox && has_background(tree[html], paint)) owner = html;
    else if (body != kNoBox && has_background(tree[body], paint)) owner = body;
    if (owner == kNoBox) return kNoBox;

    const Box& b = tree[owner];
    const BoxId parent = b.parent;
    const ComputedStyle* ps = parent == kNoBox ? nullptr : tree[parent].style;
    const double fs = font_size_px(b.style, ps, ctx);
    const Rect canvas(0, 0, ctx.viewport_width_px, ctx.viewport_height_px);
    const LinearColor color = resolve_color(b.style, "background-color");
    // The style is passed so the canvas can be cached: it is the one texture
    // that is always viewport-sized, and re-rasterizing it was the single
    // largest cost in an update on every page that has a gradient body.
    if (!paint_layered_background(layers_of(b, paint), color, canvas, BorderRadii::zero(), ctx, fs, paint,
                                  1, nullptr, nullptr, nullptr, b.style) &&
        color.a > 0) {
        Mesh mesh;
        tessellate_rect(canvas, color, &mesh);
        draw_mesh(std::move(mesh), paint.backend, {});
    }
    return owner;
}

} // namespace

void trim_image_cache(const BoxTree& tree, BoxId root, ImageStore& images) {
    if (!images.needs_trim()) return;
    std::set<std::string> live;
    const auto retain = [&](std::string_view url) {
        if (!url.empty()) live.insert(images.resolve(url));
    };
    for (BoxId id = root; tree.valid(id);) {
        const Box& box = tree[id];
        if (box.element && box.element->tag_name() == "img") retain(box.element->get_attribute("src"));
        retain(box.list_marker_image);
        if (box.style) {
            retain(border_image_url(box.style));
            const auto background = get(box.style, WEVA_PROP("background-image")), mask = get(box.style, WEVA_PROP("mask-image"));
            if ((!background.empty() && background != "none") || (!mask.empty() && mask != "none")) {
                for (const auto& layer : resolve_background_layers(box.style, resolve_color(box.style, "color")))
                    retain(layer.url);
            }
        }
        if (box.first_child != kNoBox) { id = box.first_child; continue; }
        while (id != root && tree[id].next_sibling == kNoBox) id = tree[id].parent;
        if (id == root) break;
        id = tree[id].next_sibling;
    }
    images.trim_unused(live);
}

double resolve_opacity(const ComputedStyle* style) {
    double value = 1;
    if (style) css_number_or_percentage(style->get(WEVA_PROP("opacity")), &value);
    return std::clamp(value, 0.0, 1.0);
}

LinearColor resolve_color(const ComputedStyle* style, std::string_view property) {
    ProfileScope prof(&g_paint_profile.colors);
    if (!style) return LinearColor::transparent();
    int id = CssPropertyRegistry::instance().id_of(property);
    for (;;) {
        CssValuePtr custom;
        const CssValue* v;
        if (id == kCustomPropertyId) {
            // Public callers can resolve names without a registered slot too.
            custom = parse_css_value(style->get(property), nullptr);
            v = custom.get();
        } else {
            // Writes/unsets invalidate this memo; inherited reads share it.
            v = style->parsed(id);
        }
        if (!v) return LinearColor::transparent();
        if (v->kind() == CssValueKind::Color) {
            const auto& c = static_cast<const CssColor&>(*v);
            return LinearColor::from_srgb(c.r, c.g, c.b, c.a);
        }
        if (v->kind() != CssValueKind::Keyword ||
            !ci_equal(static_cast<const CssKeyword&>(*v).name, "currentcolor"))
            return LinearColor::transparent();
        static const int color_id = CssPropertyRegistry::instance().id_of("color");
        // On other properties currentColor uses this element's color. On
        // color itself it inherits. Walk iteratively so authored chains do
        // not consume one stack frame per ancestor; never cache the result.
        if (id == color_id) style = style->inherit_parent();
        id = color_id;
        if (!style) return LinearColor(0, 0, 0, 1);
    }
}

bool resolve_transform(const ComputedStyle* style, const LayoutContext& ctx,
                       double font_size, double width, double height, Transform2D* out) {
    return parse_transform(style, ctx, font_size, width, height, out);
}

bool resolve_clip_path(const ComputedStyle* style, const LayoutContext& ctx, double font_size,
                       const Rect& box, std::vector<ClipPoint>* out) {
    return parse_clip_path(style, ctx, font_size, box, out);
}

bool has_transform_property(const ComputedStyle* style) {
    if (!style) return false;
    TransformMemo& memo = transform_memo(style);
    if (memo.present_known) return memo.present;
    static const int ids[] = {
        CssPropertyRegistry::instance().id_of("transform"),
        CssPropertyRegistry::instance().id_of("translate"),
        CssPropertyRegistry::instance().id_of("rotate"),
        CssPropertyRegistry::instance().id_of("scale"),
    };
    bool present = false;
    for (const int id : ids) {
        const std::string_view v = style->get(id);
        if (!v.empty() && v != "none") { present = true; break; }
    }
    memo.present_known = true;
    memo.present = present;
    return present;
}

BorderRadii resolve_border_radii(const ComputedStyle* style, double width, double height,
                                 const LayoutContext& ctx, double font_size) {
    if (!style) return BorderRadii::zero();
    static const auto& registry = CssPropertyRegistry::instance();
    static const int top_left = registry.id_of("border-top-left-radius");
    static const int top_right = registry.id_of("border-top-right-radius");
    static const int bottom_right = registry.id_of("border-bottom-right-radius");
    static const int bottom_left = registry.id_of("border-bottom-left-radius");
    return BorderRadii(corner(style, top_left, ctx, font_size, width, height),
                       corner(style, top_right, ctx, font_size, width, height),
                       corner(style, bottom_right, ctx, font_size, width, height),
                       corner(style, bottom_left, ctx, font_size, width, height));
}

void paint_box_decorations(const BoxTree& tree, BoxId id, const LayoutContext& ctx,
                           double origin_x, double origin_y, Mesh* out, bool with_background,
                           bool skip_border) {
    const Box& b = tree[id];
    if (!b.style || b.width <= 0 || b.height <= 0) return;

    const BoxId parent = b.parent;
    const ComputedStyle* ps = parent == kNoBox ? nullptr : tree[parent].style;
    const double fs = font_size_px(b.style, ps, ctx);
    const Rect border_box(origin_x, origin_y, b.width, b.height);
    const BorderRadii radii = resolve_border_radii(b.style, b.width, b.height, ctx, fs);

    const LinearColor bg = resolve_color(b.style, "background-color");
    paint_resolved_decorations(b, border_box, radii, bg, out, with_background, skip_border);
}

void build_text_geometry(std::string_view text, double x, double baseline_y, double font_size,
                         const LinearColor& color, const PaintContext& paint, Mesh* out,
                         double letter_spacing, const FaceHandle* face_override,
                         const Transform2D* transform, std::vector<uint32_t>* color_quads,
                         double line_offset) {
    ProfileScope prof(&g_paint_profile.text);
    if (!paint.font || !paint.atlas || text.empty()) return;
    const FaceHandle face = face_override ? *face_override : paint.face;
    std::vector<ShapedGlyph> glyphs;
    paint.font->shape(face, text, font_size, &glyphs);
    const double scale = text_raster_scale(transform);
    // Counted from the start of the line, or without subpixel glyphs the run.
    const bool subpixel = GlyphPen::subpixel(paint.font, font_size * scale);
    GlyphPen pen(paint.font, font_size, scale, subpixel ? line_offset : 0, letter_spacing);
    const bool aligned = !transform || (std::abs(transform->b) < 1e-6 && std::abs(transform->c) < 1e-6 &&
                                        std::abs(transform->a) > 1e-6 && std::abs(transform->d) > 1e-6);
    const auto snap = [](double v, double by, double shift) { return (std::round(v * by + shift) - shift) / by; };
    double line_x = x - line_offset, line_y = baseline_y;
    if (subpixel && aligned) {
        line_x = transform ? snap(line_x, transform->a, transform->tx) : std::round(line_x);
        line_y = transform ? snap(line_y, transform->d, transform->ty) : std::round(line_y);
    }

    // Atlas entries live in stable map nodes; get() never erases them. A
    // bounded stack batch resolves each slot once, then reserves exactly the
    // geometry that has ink. Long whitespace runs do not reserve empty quads.
    constexpr size_t batch_size = 64;
    std::array<const GlyphSlot*, batch_size> slots;
    std::array<double, batch_size> origins;
    for (size_t start = 0; start < glyphs.size(); start += batch_size) {
        const size_t count = std::min(batch_size, glyphs.size() - start);
        size_t visible = 0;
        for (size_t i = 0; i < count; ++i) {
            slots[i] = paint.atlas->get(paint.font, face, pen.next(glyphs[start + i], &origins[i]), pen.px());
            if (slots[i]) ++visible;
        }
        out->reserve_append(visible * 4, visible * 6);
        for (size_t index = 0; index < count; ++index) {
            const ShapedGlyph& g = glyphs[start + index];
            const GlyphSlot* slot = slots[index];
            // A glyph with no bitmap — a space, or one the face does not have —
            // has still advanced the pen. Skipping the advance would close the
            // gaps between words.
            if (slot) {
                // SNAPPED to whole pixels. The atlas holds one bitmap per glyph,
                // rasterised on the pixel grid, and the quad spans exactly its
                // texels — so if the quad starts at a fraction, every texel column
                // straddles two pixels. A backend sampling the atlas with nearest
                // filtering (which is what keeps text crisp, and what both of ours
                // do) then drops some columns and doubles others: stems come out
                // 1px here and 2px there inside one word, and diagonals break up.
                //
                // Placing it at a fraction is only right with a bitmap for that
                // fraction, as a browser rasterises. A font that has them is
                // placed by GlyphPen: the line starts on a whole pixel and every
                // glyph is whole pixels from there. Otherwise only the bitmap is
                // snapped, up to half a pixel away from where the pen is.
                //
                // bearing_y measures UP from the baseline, so the quad's top edge
                // is above it.
                double gx, gy;
                if (subpixel) {
                    gx = line_x + (origins[index] + slot->bearing_x) / scale;
                    gy = line_y - (std::round(g.y_offset * scale) + slot->bearing_y) / scale;
                } else {
                    gx = x + origins[index] + slot->bearing_x / scale;
                    gy = baseline_y - g.y_offset - slot->bearing_y / scale;
                    if (transform && aligned) {
                        gx = snap(gx, transform->a, transform->tx);
                        gy = snap(gy, transform->d, transform->ty);
                    } else if (!transform) {
                        gx = std::round(gx);
                        gy = std::round(gy);
                    }
                }
                const uint32_t base = static_cast<uint32_t>(out->vertices.size());
                // A colour glyph carries its own colours in the atlas; only the
                // text's alpha applies to it (CSS Fonts 4 §5.2 — `color` does not
                // tint a colour font's glyphs).
                const LinearColor glyph_color =
                    slot->is_color ? LinearColor(1.f, 1.f, 1.f, color.a) : color;
                if (slot->is_color && color_quads) color_quads->push_back(base / 4);
                const auto v = [&](double px, double py, float u, float w) {
                    Vertex vt;
                    vt.position = {static_cast<float>(px), static_cast<float>(py)};
                    vt.color = glyph_color;
                    vt.tex_coord = {u, w};
                    return vt;
                };
                out->vertices.push_back(v(gx, gy, slot->u0, slot->v0));
                out->vertices.push_back(v(gx + slot->width / scale, gy, slot->u1, slot->v0));
                out->vertices.push_back(v(gx + slot->width / scale, gy + slot->height / scale, slot->u1, slot->v1));
                out->vertices.push_back(v(gx, gy + slot->height / scale, slot->u0, slot->v1));
                for (uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u}) out->indices.push_back(base + i);
            }
        }
    }
}

void paint_tree(const BoxTree& tree, BoxId root, const LayoutContext& ctx,
                RenderInterface* backend) {
    PaintContext p;
    p.backend = backend;
    paint_tree(tree, root, ctx, p);
}

namespace {

// The character boundary in `text` nearest `dx` pixels from its start, where
// `dx` is measured the way the run was drawn. Rounds to the nearer edge of the
// character it lands in: clicking the right half of a glyph puts the cursor
// after it, which is what every text box does.
size_t offset_nearest(std::string_view text, double dx, double font_size, double spacing,
                      const FaceHandle& face, const PaintContext& paint) {
    if (dx <= 0 || text.empty()) return 0;
    std::vector<size_t> boundaries{0};
    Graphemes clusters(text, GraphemeProfile::BrowserCaret);
    size_t end = 0;
    while (clusters.next(&end)) boundaries.push_back(end);
    const auto width = [&](size_t index) {
        return text_advance(text.substr(0, boundaries[index]), font_size, paint, face, spacing);
    };
    size_t low = 0, high = boundaries.size() - 1;
    if (dx >= width(high)) return text.size();
    // LTR text advances are ordered. Binary search avoids shaping every
    // prefix of a long value while dragging its selection.
    while (high - low > 1) {
        const size_t mid = low + (high - low) / 2;
        if (width(mid) <= dx) low = mid;
        else high = mid;
    }
    return dx - width(low) < width(high) - dx ? boundaries[low] : boundaries[high];
}

}   // namespace

double input_text_scroll(const BoxTree& tree, BoxId box, const LayoutContext& ctx,
                         const PaintContext& paint, bool reveal_caret, double* out_maximum) {
    if (out_maximum) *out_maximum = 0;
    if (!tree.valid(box)) return 0;
    const Box& b = tree[box];
    if (!b.element || b.element != paint.caret.element || b.element->tag_name() != "input") return 0;
    ControlText text;
    if (!form_control_text(b, &text) || text.placeholder) return 0;
    const double width = b.width - b.border_left - b.border_right - b.padding_left - b.padding_right;
    if (width <= 1) return 0;
    const auto* parent_style = b.parent == kNoBox ? nullptr : tree[b.parent].style;
    const double fs = font_size_px(b.style, parent_style, ctx);
    const auto face = face_for_run(b, ctx, paint);
    const double spacing = letter_spacing_of(b.style, ctx, fs);
    const double total = text_advance(text.text, fs, paint, face, spacing);
    const double maximum = std::max(0.0, total - width + 1);
    if (out_maximum) *out_maximum = maximum;
    double scroll = std::clamp(paint.caret.text_scroll_x, 0.0, maximum);
    if (!reveal_caret) return scroll;
    const size_t offset = text.display_offset(static_cast<size_t>(std::max(0, paint.caret.index)));
    const double caret = text_advance(std::string_view(text.text).substr(0, offset), fs, paint, face, spacing);
    if (caret < scroll) scroll = caret;
    else if (caret - scroll > width - 1) scroll = caret - width + 1;
    return std::clamp(scroll, 0.0, maximum);
}

static Rect transform_layout_rect(const BoxTree& tree, BoxId target, const LayoutContext& ctx, Rect rect) {
    double x = 0, y = 0;
    Transform2D transform;
    for (BoxId id = target; id != kNoBox; id = tree[id].parent) {
        const Box& ancestor = tree[id];
        if (ancestor.kind == BoxKind::Text || ancestor.kind == BoxKind::Line ||
            ancestor.kind == BoxKind::AnonymousBlock || ancestor.kind == BoxKind::AnonymousInline || !ancestor.style) continue;
        const auto* parent_style = ancestor.parent == kNoBox ? nullptr : tree[ancestor.parent].style;
        const double fs = font_size_px(ancestor.style, parent_style, ctx);
        Transform2D local;
        if (!parse_transform(ancestor.style, ctx, fs, ancestor.width, ancestor.height, &local)) continue;
        visual_position(tree, id, &x, &y);
        transform = transform.multiply(Transform2D::translate(static_cast<float>(-x), static_cast<float>(-y))
            .multiply(local).multiply(Transform2D::translate(static_cast<float>(x), static_cast<float>(y))));
    }
    const double xs[] = {rect.x, rect.x + rect.width, rect.x + rect.width, rect.x};
    const double ys[] = {rect.y, rect.y, rect.y + rect.height, rect.y + rect.height};
    double left = 0, top = 0, right = 0, bottom = 0;
    for (int i = 0; i < 4; ++i) {
        transform.apply(xs[i], ys[i], &x, &y);
        if (i == 0) { left = right = x; top = bottom = y; }
        else { left = std::min(left, x); right = std::max(right, x); top = std::min(top, y); bottom = std::max(bottom, y); }
    }
    rect = Rect(left, top, right - left, bottom - top);
    return rect;
}

bool text_caret_bounds(const BoxTree& tree, BoxId box, const LayoutContext& ctx,
                       const PaintContext& paint, Rect* out) {
    if (!out || !tree.valid(box) || !paint.font || !paint.atlas) return false;
    const Box& field = tree[box];
    if (!field.element || field.width <= 0 || field.height <= 0) return false;
    const BoxId target = tree.valid(paint.caret.run) ? paint.caret.run : box;
    const Box& b = tree[target];
    double x = 0, y = 0;
    visual_position(tree, target, &x, &y);
    const auto color = resolve_color(b.style, "color");
    const auto face = face_for_run(b, ctx, paint);
    if (target != box) {
        const size_t offset = std::min(paint.caret.run_offset, b.text.size());
        x += measured_width(b.text.substr(0, offset), b, color, paint, face,
                            letter_spacing_of(b.style, ctx, b.font_size) + b.justify_letter_spacing);
        *out = Rect(x, y, 1, b.height > 0 ? b.height : b.font_size);
    } else {
        const auto* parent_style = b.parent == kNoBox ? nullptr : tree[b.parent].style;
        const double fs = font_size_px(b.style, parent_style, ctx);
        FontInterfaceMetrics default_metrics(paint.font, face);
        const FontMetrics* metrics = control_metrics(ctx, b.style);
        if (!metrics) metrics = &default_metrics;
        const double line_height = metrics->line_height(fs);
        const double content_height = b.height - b.border_top - b.border_bottom - b.padding_top - b.padding_bottom;
        ControlText text;
        form_control_text(b, &text);
        const size_t offset = text.placeholder ? 0 : text.display_offset(static_cast<size_t>(std::max(0, paint.caret.index)));
        const double advance = text_advance(std::string_view(text.text).substr(0, offset), fs, paint, face,
                                            letter_spacing_of(b.style, ctx, fs));
        const double top = control_text_offset(b, text.centered, content_height, *metrics, fs);
        const double visible_top = std::max(0.0, top);
        const double visible_bottom = std::min(content_height, top + line_height);
        *out = Rect(x + b.border_left + b.padding_left + advance - paint.caret.text_scroll_x,
                    y + b.border_top + b.padding_top + visible_top,
                    1, std::max(0.0, visible_bottom - visible_top));
    }
    *out = transform_layout_rect(tree, target, ctx, *out);
    return out->height > 0;
}

static size_t mapped_offset_nearest(const Box& run, double x, double spacing,
                                    FaceHandle face, const PaintContext& paint) {
    if (run.preserved_tab) return x < run.width * .5 ? 0 : 1;
    return offset_nearest(run.text, x, run.font_size, spacing, face, paint);
}

bool navigate_text_line(const BoxTree& tree, BoxId box, const LayoutContext& ctx,
                        const PaintContext& paint, int direction, double* preferred_x,
                        size_t* offset, bool* downstream) {
    if (!tree.valid(box) || !tree[box].element) return false;
    const std::string_view source = tree[box].element->form_edit_value();
    if (source.empty()) { *offset = 0; *downstream = false; return true; }
    struct Run { BoxId id, line; double x; size_t start; };
    std::vector<Run> runs;
    const auto collect = [&](auto&& self, BoxId id, double x) -> void {
        for (BoxId child = tree[id].first_child; child != kNoBox; child = tree[child].next_sibling) {
            const auto& b = tree[child];
            const double cx = x + b.x;
            const auto source_at = text_source_offset(b, source);
            if (b.kind == BoxKind::Text && tree[id].kind == BoxKind::Line &&
                b.source_control == tree[box].element && source_at)
                runs.push_back({child, id, cx, *source_at});
            self(self, child, cx);
        }
    };
    collect(collect, box, 0);
    if (runs.empty()) return false;
    const size_t index = std::min(source.size(), size_t(std::max(0, paint.caret.index)));
    size_t current = 0;
    bool found = false;
    for (size_t i = 0; i < runs.size(); ++i) {
        const auto& r = runs[i];
        if (index >= r.start && index <= r.start + text_source_length(tree[r.id])) {
            current = i; found = true;
            if (!paint.caret.downstream) break;
        } else if (!found && r.start <= index) current = i;
    }
    const Run& active = runs[current];
    const Box& active_box = tree[active.id];
    if (!std::isfinite(*preferred_x)) {
        const auto face = face_for_run(active_box, ctx, paint);
        *preferred_x = active.x + measured_width(active_box.text.substr(0, source_to_display(active_box, index > active.start ? index - active.start : 0)),
            active_box, {}, paint, face,
            letter_spacing_of(active_box.style, ctx, active_box.font_size) + active_box.justify_letter_spacing);
    }
    size_t first = current, last = current;
    while (first > 0 && runs[first - 1].line == active.line) --first;
    while (last + 1 < runs.size() && runs[last + 1].line == active.line) ++last;
    if (direction == -2) { *offset = runs[first].start; *downstream = true; return true; }
    if (direction == 2) {
        *offset = runs[last].start + text_source_length(tree[runs[last].id]);
        *downstream = false; return true;
    }
    if (direction == -3) {
        const size_t boundary = index == 0 ? std::string_view::npos : source.rfind('\n', index - 1);
        if (boundary == std::string_view::npos) { *offset = 0; *downstream = true; return true; }
        last = 0;
        while (last + 1 < runs.size() && runs[last + 1].start <= boundary) ++last;
        first = last;
        while (first > 0 && runs[first - 1].line == runs[last].line) --first;
    } else if (direction == 3) {
        const size_t boundary = source.find('\n', index);
        if (boundary == std::string_view::npos) { *offset = source.size(); *downstream = false; return true; }
        first = 0;
        while (first + 1 < runs.size() && runs[first].start < boundary + 1) ++first;
        last = first;
        while (last + 1 < runs.size() && runs[last + 1].line == runs[first].line) ++last;
    } else if (direction < 0) {
        if (first == 0) { *offset = 0; *downstream = true; return true; }
        last = first - 1; first = last;
        while (first > 0 && runs[first - 1].line == runs[last].line) --first;
    } else {
        if (last + 1 == runs.size()) { *offset = source.size(); *downstream = false; return true; }
        first = last + 1; last = first;
        while (last + 1 < runs.size() && runs[last + 1].line == runs[first].line) ++last;
    }
    size_t best = first;
    double distance = 1e300;
    for (size_t i = first; i <= last; ++i) {
        const auto& r = runs[i];
        const double d = std::max({r.x - *preferred_x, *preferred_x - r.x - tree[r.id].width, 0.0});
        if (d < distance) { distance = d; best = i; }
    }
    const Run& target = runs[best];
    const Box& run = tree[target.id];
    *offset = target.start + mapped_offset_nearest(run, *preferred_x - target.x,
        letter_spacing_of(run.style, ctx, run.font_size) + run.justify_letter_spacing,
        face_for_run(run, ctx, paint), paint);
    *downstream = *offset == runs[first].start;
    return true;
}

size_t control_text_offset_at(const BoxTree& tree, BoxId box, const LayoutContext& ctx,
                              const PaintContext& paint, double x) {
    if (!tree.valid(box)) return 0;
    const Box& b = tree[box];
    ControlText t;
    if (!form_control_text(b, &t) || t.placeholder) return 0;
    const ComputedStyle* ps = b.parent == kNoBox ? nullptr : tree[b.parent].style;
    const double fs = b.style ? font_size_px(b.style, ps, ctx) : ctx.root_font_size_px;
    double ox = 0, oy = 0;
    visual_position(tree, box, &ox, &oy);
    const double content_left = ox + b.border_left + b.padding_left;
    const double scroll = paint.caret.element == b.element ? paint.caret.text_scroll_x : 0;
    return t.source_offset(offset_nearest(t.text, x - content_left + scroll, fs,
                         letter_spacing_of(b.style, ctx, fs), face_for_run(b, ctx, paint), paint));
}

size_t run_text_offset_at(const BoxTree& tree, BoxId box, const LayoutContext& ctx,
                          const PaintContext& paint, std::string_view source, double origin_x,
                          double origin_y, double x, double y) {
    if (!tree.valid(box) || source.empty()) return 0;
    // The runs of this element, with where each sits: fragments in line boxes,
    // never the unsplit run they came from.
    struct Candidate {
        BoxId id;
        double x, y, height;
        size_t offset;
    };
    std::vector<Candidate> runs;
    const std::function<void(BoxId, double, double)> collect = [&](BoxId id, double ox, double oy) {
        for (BoxId c = tree[id].first_child; c != kNoBox; c = tree[c].next_sibling) {
            const Box& cb = tree[c];
            const double cx = ox + cb.x, cy = oy + cb.y;
            const auto source_at = text_source_offset(cb, source);
            if (cb.kind == BoxKind::Text && tree[cb.parent].kind == BoxKind::Line &&
                source_at) {
                runs.push_back({c, cx, cy, cb.height,
                                *source_at});
            }
            collect(c, cx - cb.scroll_x, cy - cb.scroll_y);
        }
    };
    const Box& b = tree[box];
    collect(box, origin_x - b.scroll_x, origin_y - b.scroll_y);
    if (runs.empty()) return 0;

    // The line first: the run whose band of the page the point is in, or the
    // nearest one above or below when the point is past the text.
    const Candidate* best = &runs.front();
    double best_distance = 1e300;
    double best_x_distance = 1e300;
    for (const Candidate& r : runs) {
        const double centre = r.y + r.height * 0.5;
        const double distance = std::fabs(y - centre);
        const double x_distance = std::max({r.x - x, x - r.x - tree[r.id].width, 0.0});
        if (distance < best_distance || (distance == best_distance && x_distance < best_x_distance)) {
            best_distance = distance;
            best_x_distance = x_distance;
            best = &r;
        }
    }
    // Then the character within that line's run, or the one nearest on it.
    const Box& run = tree[best->id];
    return best->offset + mapped_offset_nearest(run, x - best->x,
                                         letter_spacing_of(run.style, ctx, run.font_size) +
                                             run.justify_letter_spacing,
                                         face_for_run(run, ctx, paint), paint);
}

std::vector<const Element*> select_options(const Element& select) {
    return form_options(select);
}

SelectListGeometry select_list_geometry(const BoxTree& tree, BoxId select_box,
                                        const LayoutContext& ctx, const Element& select) {
    SelectListGeometry g;
    if (!tree.valid(select_box)) return g;
    const Box& b = tree[select_box];
    const std::vector<const Element*> options = select_rows(select);
    if (options.empty()) return g;
    const ComputedStyle* ps = b.parent == kNoBox ? nullptr : tree[b.parent].style;
    const double fs = b.style ? font_size_px(b.style, ps, ctx) : ctx.root_font_size_px;
    const FontMetrics* m = control_metrics(ctx, b.style);
    const double line = m ? m->line_height(fs) : fs * kDefaultLineHeightFactor;
    g.row_height = std::ceil(line) + 6;   // a little air, as a native list has
    g.count = static_cast<int>(options.size());
    double x = 0, y = 0;
    visual_position(tree, select_box, &x, &y);
    // Below the control, its width, and as tall as it needs -- capped so a
    // hundred options do not run off the bottom of the world. Past the cap the
    // list SCROLLS rather than hiding what does not fit, which is the whole
    // difference between a long list and a truncated one.
    const double height = std::min(g.row_height * g.count, 320.0);
    g.rows = std::max(1, static_cast<int>(height / g.row_height));
    const Rect anchor = transform_layout_rect(tree, select_box, ctx, Rect(x, y, b.width, b.height));
    if (anchor.width <= 0 || anchor.height <= 0) return g;
    g.box = Rect(anchor.x, anchor.bottom(), anchor.width, height);
    // Flipped above when there is no room below, the way a native list does.
    if (g.box.bottom() > ctx.viewport_height_px && anchor.y - height >= 0) {
        g.box.y = anchor.y - height;
    }
    g.visible = true;
    return g;
}

// The open list, painted after the tree so it covers what it opens over.
void paint_select_popup(const BoxTree& tree, const LayoutContext& ctx, const PaintContext& paint,
                        TextureHandle atlas_texture) {
    const Element* select = paint.popup.element;
    if (!select || !paint.backend) return;
    BoxId box = kNoBox;
    for (int i = 0; i < tree.size(); ++i) {
        if (tree[i].element == select && tree[i].kind == BoxKind::Block) {
            box = i;
            break;
        }
    }
    if (box == kNoBox) return;
    const SelectListGeometry g = select_list_geometry(tree, box, ctx, *select);
    if (!g.visible) return;
    const std::vector<const Element*> options = select_options(*select);
    const auto rows = select_rows(*select);
    const auto* highlighted = paint.popup.highlighted >= 0 && paint.popup.highlighted < static_cast<int>(options.size())
        ? options[static_cast<size_t>(paint.popup.highlighted)] : nullptr;

    // Nothing above it clips it: the list is drawn over whatever it opens on
    // top of, which is the whole point of a dropdown.
    paint.backend->set_scissor(nullptr);
    const Box& b = tree[box];
    const ComputedStyle* ps = b.parent == kNoBox ? nullptr : tree[b.parent].style;
    const double fs = b.style ? font_size_px(b.style, ps, ctx) : ctx.root_font_size_px;
    // The control's own colours, so a styled select gets a list that matches
    // rather than a white box in the middle of a dark page.
    LinearColor background = resolve_color(b.style, "background-color");
    if (background.a < 0.9f) background = LinearColor::from_srgb(255, 255, 255, 1.0f);
    const LinearColor text = resolve_color(b.style, "color");
    const LinearColor border = LinearColor(text.r, text.g, text.b, 0.35f);

    Mesh panel;
    tessellate_rect(g.box, background, &panel, false);
    draw_mesh(std::move(panel), paint.backend, {}, 1.0, nullptr, nullptr, nullptr);
    // A hairline border, so the list reads as being above the page.
    for (const Rect& edge : {Rect(g.box.x, g.box.y, g.box.width, 1),
                             Rect(g.box.x, g.box.bottom() - 1, g.box.width, 1),
                             Rect(g.box.x, g.box.y, 1, g.box.height),
                             Rect(g.box.right() - 1, g.box.y, 1, g.box.height)}) {
        Mesh line;
        tessellate_rect(edge, border, &line, false);
        draw_mesh(std::move(line), paint.backend, {}, 1.0, nullptr, nullptr, nullptr);
    }

    const Recti clip{static_cast<int>(std::ceil(g.box.x + 1)), static_cast<int>(std::ceil(g.box.y + 1)),
                     std::max(0, static_cast<int>(std::floor(g.box.width - 2))),
                     std::max(0, static_cast<int>(std::floor(g.box.height - 2)))};
    paint.backend->set_scissor(&clip);
    const int first = std::clamp(paint.popup.first_row, 0, std::max(0, g.count - g.rows));
    for (int row = 0; row < g.rows && first + row < g.count; ++row) {
        const int i = first + row;
        const auto* entry = rows[static_cast<size_t>(i)];
        const bool group = entry->tag_name() == "optgroup";
        const bool disabled = group ? entry->has_attribute("disabled") : option_disabled(*entry);
        const bool active = entry == highlighted && !group && !disabled;
        const double row_y = g.box.y + row * g.row_height;
        const auto row_text = popup_text_style(*entry, b, fs, ctx, paint);
        // Options have styles even though they have no layout boxes in a
        // collapsed select. Paint their authored background behind the label,
        // otherwise a dark option's light text lands on the UA white panel.
        const LinearColor row_background = resolve_color(row_text.style, "background-color");
        if (row_background.a > 0) {
            Mesh fill;
            tessellate_rect(Rect(g.box.x + 1, row_y, g.box.width - 2, g.row_height),
                            row_background, &fill, false);
            draw_mesh(std::move(fill), paint.backend, {}, 1.0, nullptr, nullptr, nullptr);
        }
        if (active) {
            Mesh band;
            tessellate_rect(Rect(g.box.x + 1, row_y, g.box.width - 2, g.row_height),
                            LinearColor::from_srgb(51, 144, 255, 0.85f), &band, false);
            draw_mesh(std::move(band), paint.backend, {}, 1.0, nullptr, nullptr, nullptr);
        }
        const std::string label = group ? std::string(entry->get_attribute("label")) : option_label(*entry);
        if (label.empty()) continue;
        const FontMetrics* metrics = control_metrics(ctx, row_text.style);
        const double ascent = metrics ? metrics->ascent(row_text.size) : row_text.size * 0.8;
        LinearColor ink = active ? LinearColor::from_srgb(255, 255, 255, 1.f) : resolve_color(row_text.style, "color");
        if (disabled) ink.a *= 0.5f;
        const double indent = !group && entry->parent() != select ? 20 : 6;
        Mesh glyphs;
        build_text_geometry(label, g.box.x + indent, row_y + (g.row_height - row_text.size) * 0.5 + ascent, row_text.size, ink,
                            paint, &glyphs, letter_spacing_of(row_text.style, ctx, row_text.size), &row_text.face);
        draw_mesh(std::move(glyphs), paint.backend, atlas_texture, 1.0, nullptr, nullptr, nullptr);
    }
    paint.backend->set_scissor(nullptr);
}

void paint_tree(const BoxTree& tree, BoxId root, const LayoutContext& ctx,
                const PaintContext& outer) {
    if (!outer.backend || root == kNoBox) return;
    // The pass's rasters wait here and run together below, before returning:
    // callers see textures filled exactly as they were when paint made them
    // inline. A caller's own queue (none today) would be flushed by it.
    RasterQueue raster_queue;
    PaintContext with_queue;
    if (!outer.raster_queue) {
        with_queue = outer;
        with_queue.raster_queue = &raster_queue;
    }
    const PaintContext& paint = outer.raster_queue ? outer : with_queue;

    g_paint_profile = PaintProfile{};
    static const bool paint_log = std::getenv("WEVA_PAINT_LOG") != nullptr;
    g_paint_profile.on = paint_log;
    const auto pass_start = std::chrono::steady_clock::now();

    TextureHandle atlas_texture{};
    double glyphs_ms = 0;
    if (paint.atlas && paint.font) {
        const auto t0 = std::chrono::steady_clock::now();
        if (paint.reuse) paint.reuse->begin_glyphs(*paint.atlas);
        // Preparation consumes each shaped run before visiting the next. Keep
        // one pass-local buffer, rather than allocating once per text/control.
        std::vector<ShapedGlyph> glyphs;
        GlyphPreparation pending(paint);
        prepare_glyphs(tree, root, ctx, paint, glyphs, pending);
        prepare_popup_glyphs(tree, ctx, paint, glyphs, pending);
        pending.flush();
        // The atlas keeps every size it was ever asked for. When that leaves
        // no room for a glyph this frame draws, it starts over and the frame
        // is requested again from nothing; the new slot version stops the
        // prepass skipping subtrees whose glyphs are no longer packed. This
        // is the one place that can do it: nothing has been drawn yet, so no
        // quad holds the coordinates of a slot that is about to move.
        while (paint.atlas->make_room()) {
            if (paint.reuse) paint.reuse->begin_glyphs(*paint.atlas);
            prepare_glyphs(tree, root, ctx, paint, glyphs, pending);
            prepare_popup_glyphs(tree, ctx, paint, glyphs, pending);
            pending.flush();
        }
        atlas_texture = paint.atlas->texture(paint.backend);
        glyphs_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }
    if (paint.reuse) paint.reuse->begin_paint(atlas_texture);
    const BoxId canvas_owner = paint_canvas(tree, root, ctx, paint);
    paint_recursive(tree, root, ctx, 0, 0, paint, atlas_texture, canvas_owner, PaintState{});
    // Last, and over everything: an open dropdown is not in the box tree.
    paint_select_popup(tree, ctx, paint, atlas_texture);
    if (paint.atlas) paint.atlas->count_late_glyphs();
    if (paint.raster_queue == &raster_queue) {
        const auto jobs_start = std::chrono::steady_clock::now();
        const size_t job_count = raster_queue.jobs.size();
        run_raster_jobs(&raster_queue, paint.backend);
        if (g_paint_profile.on) {
            std::fprintf(stderr, "    paint: %zu raster jobs %6.2f ms\n", job_count,
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                   jobs_start).count());
        }
    }

    if (g_paint_profile.on) {
        const double total =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pass_start)
                .count();
        const PaintProfile& p = g_paint_profile;
        std::fprintf(stderr,
                     "    paint: glyphs %6.2f  shadows %6.2f (tess %5.2f draw %5.2f over %d "
                     "layers)  text %6.2f  backgrounds %6.2f  filters %6.2f  rest %6.2f  (total %6.2f ms)"
                     "  [submit %6.2f in %ld draws, %ld clipped]"
                     "  [%d shadow tex: raster %5.2f blur %5.2f punch %5.2f upload %5.2f]"
                     "  [%d filter tex: raster %5.2f blur %5.2f upload %5.2f]"
                     "  [of which: decoration build %5.2f draw %5.2f; colors %5.2f]"
                     "  [%d glyph subtrees reused]\n",
                     glyphs_ms, p.shadows, p.shadow_tess, p.shadow_draw, p.shadow_layers, p.text,
                     p.backgrounds, p.filters,
                     total - glyphs_ms - p.shadows - p.text - p.backgrounds - p.filters, total,
                     p.submit, p.submit_calls, p.submit_clipped, p.shadow_textures,
                     p.shadow_raster, p.shadow_blur, p.shadow_punch, p.shadow_upload,
                     p.filter_textures, p.filter_raster, p.filter_blur, p.filter_upload,
                     p.decoration_build, p.decoration_draw, p.colors, p.glyph_subtrees_reused);
    }
}

} // namespace weva
