#pragma once
#include "weva/box.h"
#include "weva/glyph_atlas.h"
#include "weva/incremental_layout.h"
#include "weva/paint.h"
#include "weva/render_interface.h"
#include "weva/tessellate.h"
#include "weva_c.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace weva {

// Collects the draw list instead of rasterizing it, so the host's own renderer
// issues the draws. This is the backend the ABI implies: the core still does
// every bit of the tessellation, and what crosses the boundary is triangles.
class CollectingBackend : public RenderInterface, public PaintReuse {
public:
    struct Draw {
        uint64_t version = 0;
        std::vector<Vertex> vertices;
        std::vector<uint32_t> indices;
        uint64_t texture = 0;
        std::optional<Recti> scissor;
        int32_t kind = WEVA_DRAW_GEOMETRY;
        BackdropEffect backdrop;
        RoundedRect rounded_rect;
        int32_t blend = WEVA_BLEND_NORMAL;
        float group_opacity = 1;
        // Opacity folded into the colours (fold_opacity_groups), and the
        // alphas as painted, kept while it is not 1.
        float folded = 1;
        std::vector<float> own_alpha;
        // BEGIN_OPACITY_GROUP only: the content its last answer was for.
        uint64_t checked = 0;
        bool apart = false;
        // Not published: the boundary of a folded group.
        bool omitted = false;
    };

    void begin_frame() {
        if (!retired_textures_.empty()) retired_textures_.clear();
        previous_draws_.swap(draws);
        draws.clear();
        previous_ranges_.swap(ranges_);
        ranges_.assign(input_versions_.size(), Range{});
        geometry_.clear();
        next_ = 1;
        reused_boxes = 0;
    }

    // Input versions are propagated from the lifecycle's changed style/box
    // origins. Ancestors depend on child paint; descendants depend on parent
    // opacity, transforms, clips and inherited values.
    void prepare_reuse(const BoxTree& tree, TextureCache* textures,
                       const std::vector<BoxId>& changed, bool reset,
                       const IncrementalLayout& layout, bool subtree_layout) {
        tree_ = &tree;
        texture_cache_ = textures;
        ++input_serial_;
        track_inputs_.assign(tree.size(), false);
        for (BoxId id : layout.paint_candidates())
            if (tree.valid(id)) track_inputs_[id] = true;
        if (reset) {
            input_versions_.assign(tree.size(), input_serial_);
            previous_ranges_.clear();
            ranges_.clear();
            boundary_inputs_.clear();
        } else {
            input_versions_.resize(tree.size(), input_serial_);
            // Retained layout children keep their own input versions. Their
            // incoming position/effects/clip are validated when paint reaches
            // the boundary. Actual style and scroll inputs below still
            // invalidate descendants normally.
            if (subtree_layout) for (BoxId id : layout.replaced()) {
                invalidate_subtree(id, &layout.retained());
                for (BoxId p = tree[id].parent; p != kNoBox; p = tree[p].parent)
                    input_versions_[p] = input_serial_;
            }
            for (BoxId id : changed) {
                invalidate_subtree(id);
                for (BoxId p = tree[id].parent; p != kNoBox; p = tree[p].parent)
                    input_versions_[p] = input_serial_;
            }
        }
    }

    void begin_glyphs(const GlyphAtlas& atlas) override {
        same_glyph_slots_ = prepared_atlas_ == &atlas &&
                            prepared_slot_version_ == atlas.slot_version();
        // Recorded quads carry slot coordinates. Once the slots have moved
        // they are wrong whatever id the host gives the next upload, and a
        // pass calls this a second time when the atlas starts over under it.
        if (!same_glyph_slots_) glyph_slots_moved_ = true;
        prepared_atlas_ = &atlas;
        prepared_slot_version_ = atlas.slot_version();
    }
    bool reuse_glyphs(BoxId id) const override {
        if (!same_glyph_slots_ || static_cast<size_t>(id) >= previous_ranges_.size()) return false;
        const Range& r = previous_ranges_[id];
        return r.version && r.version == input_versions_[id];
    }
    void set_glyphs_skipped(BoxId id, bool skipped) override {
        if (static_cast<size_t>(id) >= glyphs_skipped_.size()) glyphs_skipped_.resize(static_cast<size_t>(id) + 1);
        glyphs_skipped_[id] = skipped;
    }
    bool glyphs_skipped(BoxId id) const override {
        return static_cast<size_t>(id) < glyphs_skipped_.size() && glyphs_skipped_[id];
    }
    void begin_paint(TextureHandle atlas) override {
        // A new glyph is uploaded as a new texture, and the slots already
        // handed out stay where they are: the same draws, naming the new one.
        same_atlas_ = (atlas.id == atlas_id_ || (atlas.id && atlas_id_)) && !glyph_slots_moved_;
        glyph_slots_moved_ = false;
        replaced_atlas_id_ = atlas.id == atlas_id_ ? 0 : atlas_id_;
        atlas_id_ = atlas.id;
    }
    bool tracks_inputs(BoxId id) const override {
        return static_cast<size_t>(id) < track_inputs_.size() && track_inputs_[id];
    }
    bool replay(BoxId id, const PaintReplayInputs& inputs) override {
        auto entry = boundary_inputs_.try_emplace(id, inputs);
        if (entry.second || !(entry.first->second == inputs)) {
            static const bool log = std::getenv("WEVA_REUSE_LOG") != nullptr;
            if (log) {
                const auto& old = entry.first->second;
                const auto same_field = [&](auto field) {
                    PaintReplayInputs a, b;
                    a.*field = old.*field;
                    b.*field = inputs.*field;
                    return a == b;
                };
                const auto* element = (*tree_)[id].element;
                const auto classes = element ? element->get_attribute("class") : std::string_view();
                std::fprintf(stderr, "  paint boundary: box=%u class='%.*s' fresh=%d "
                    "position=(%.17g,%.17g)->(%.17g,%.17g) opacity=%d transform=%d "
                    "scissor=%d clip=%d filter=%d overflow=%d cb=%u/%u->%u/%u canvas=%u->%u\n", static_cast<unsigned>(id),
                    static_cast<int>(classes.size()), classes.data(), entry.second,
                    old.x, old.y, inputs.x, inputs.y, old.opacity != inputs.opacity,
                    old.transformed != inputs.transformed || (old.transformed && old.xform != inputs.xform),
                    !same_field(&PaintReplayInputs::scissor), !same_field(&PaintReplayInputs::clip),
                    !same_field(&PaintReplayInputs::filter), !same_field(&PaintReplayInputs::overflow),
                    static_cast<unsigned>(old.absolute_cb), static_cast<unsigned>(old.fixed_cb),
                    static_cast<unsigned>(inputs.absolute_cb), static_cast<unsigned>(inputs.fixed_cb),
                    static_cast<unsigned>(old.canvas_owner),
                    static_cast<unsigned>(inputs.canvas_owner));
            }
            invalidate_subtree(id);
            entry.first->second = inputs;
        }
        return replay(id);
    }
    bool replay(BoxId id) override {
        if (!same_atlas_ || static_cast<size_t>(id) >= previous_ranges_.size()) return false;
        const Range& r = previous_ranges_[id];
        if (!r.version || r.version != input_versions_[id]) return false;
        // A transient texture may have been released since the last frame.
        // Check before moving anything, so a miss has no observable output.
        for (size_t i = r.begin; i < r.end; ++i) {
            const uint64_t tex = previous_draws_[i].texture;
            if (tex && tex != replaced_atlas_id_ && textures.find(tex) == textures.end()) return false;
        }
        const size_t start = draws.size();
        for (size_t i = r.begin; i < r.end; ++i) {
            Draw& kept = previous_draws_[i];
            if (kept.texture && kept.texture == replaced_atlas_id_) {
                kept.texture = atlas_id_;
                kept.version = next_draw_version_++;
            }
            if (texture_cache_) texture_cache_->retain(TextureHandle{kept.texture});
            draws.push_back(std::move(previous_draws_[i]));
        }
        relocate_ranges(id, r.begin, start);
        ++reused_boxes;
        return true;
    }
    void begin_box(BoxId id) override {
        ranges_[id] = Range{draws.size(), draws.size(), input_versions_[id]};
    }
    void end_box(BoxId id) override { ranges_[id].end = draws.size(); }
    size_t reused_boxes = 0;

    GeometryHandle compile_geometry(const std::vector<Vertex>& v,
                                    const std::vector<uint32_t>& i) override {
        const GeometryHandle h{next_++};
        geometry_[h.id] = {v, i};
        return h;
    }
    // Delegates, so the two entry points cannot drift apart: what a draw
    // looks like is decided in one place, below.
    void render_geometry(GeometryHandle g, Vec2 t, TextureHandle tex) override {
        auto it = geometry_.find(g.id);
        if (it == geometry_.end()) return;
        render_mesh(it->second.first, it->second.second, t, tex);
    }
    void release_geometry(GeometryHandle g) override { geometry_.erase(g.id); }

    // The whole of what render_geometry does, minus the map.
    void render_mesh(std::vector<Vertex> vertices, std::vector<uint32_t> indices, Vec2 t,
                     TextureHandle tex) override {
        Draw d;
        d.vertices = std::move(vertices);
        d.indices = std::move(indices);
        // Baked in here rather than passed through, as render_geometry does:
        // the ABI hands over geometry that is ready to upload.
        if (t.x != 0 || t.y != 0) {
            for (Vertex& v : d.vertices) {
                v.position.x += t.x;
                v.position.y += t.y;
            }
        }
        if (scissor_ && !inside_scissor(d.vertices)) {
            Mesh clipped;
            clip_triangles(d.vertices, d.indices,
                           Rect(scissor_->x, scissor_->y, scissor_->width, scissor_->height),
                           &clipped);
            if (clipped.empty()) return;
            d.vertices = std::move(clipped.vertices);
            d.indices = std::move(clipped.indices);
        }
        d.texture = tex.id;
        d.scissor = scissor_;
        d.blend = blend_;
        d.version = next_draw_version_++;
        draws.push_back(std::move(d));
    }

    void render_rounded_rect(const RoundedRect& shape, const std::vector<Vertex>& v,
                             const std::vector<uint32_t>& i) override {
        render_rounded_rect_owned(shape, v, i);
    }
    void render_rounded_rect_owned(const RoundedRect& shape, std::vector<Vertex> v,
                                   std::vector<uint32_t> i) override {
        // The tessellation still travels, so a host that does not know this
        // kind uploads it and draws the same shape.
        Draw d;
        d.kind = WEVA_DRAW_ROUNDED_RECT;
        d.rounded_rect = shape;
        d.vertices = std::move(v);
        d.indices = std::move(i);
        d.blend = blend_;
        if (scissor_) {
            // Only a shape that actually CROSSES the scissor needs cutting. A
            // scissor is in force for very nearly every box -- the viewport is
            // one -- so clipping unconditionally would downgrade every shape to
            // triangles and the description would never survive to a host.
            const double sx0 = scissor_->x, sy0 = scissor_->y;
            const double sx1 = sx0 + scissor_->width, sy1 = sy0 + scissor_->height;
            // A pixel of slack for the coverage ramp the tessellation carries.
            const bool inside = shape.x - 1 >= sx0 && shape.y - 1 >= sy0 &&
                                shape.x + shape.width + 1 <= sx1 &&
                                shape.y + shape.height + 1 <= sy1;
            if (!inside) {
                Mesh clipped;
                clip_triangles(d.vertices, d.indices, Rect(sx0, sy0, scissor_->width,
                                                           scissor_->height), &clipped);
                if (clipped.empty()) return;
                d.vertices = std::move(clipped.vertices);
                d.indices = std::move(clipped.indices);
                // Cut triangles no longer match the description, so the host
                // must use them rather than the shape.
                d.kind = WEVA_DRAW_GEOMETRY;
            }
        }
        d.scissor = scissor_;
        d.version = next_draw_version_++;
        draws.push_back(std::move(d));
    }

    // A group costs the host a surface the size of the page. Shapes that do
    // not touch each other look the same with the opacity in their own
    // colours, so such a group is published without its boundaries.
    void fold_opacity_groups() {
        open_groups_.clear();
        factors_.assign(draws.size(), 1);
        bool any = false;
        for (size_t i = 0; i < draws.size(); ++i) {
            Draw& d = draws[i];
            any = any || d.folded != 1;
            if (d.kind == WEVA_DRAW_BEGIN_OPACITY_GROUP) {
                d.omitted = false;
                open_groups_.push_back(i);
            } else if (d.kind == WEVA_DRAW_END_OPACITY_GROUP) {
                d.omitted = false;
                if (open_groups_.empty()) continue;
                const size_t begin = open_groups_.back();
                open_groups_.pop_back();
                if (!shapes_are_apart(begin, i)) continue;
                draws[begin].omitted = d.omitted = any = true;
                for (size_t k = begin + 1; k < i; ++k) factors_[k] *= draws[begin].group_opacity;
            }
        }
        if (!any) return;
        for (size_t i = 0; i < draws.size(); ++i) {
            Draw& d = draws[i];
            if (d.folded == factors_[i] || d.kind == WEVA_DRAW_BEGIN_OPACITY_GROUP ||
                d.kind == WEVA_DRAW_END_OPACITY_GROUP) continue;
            if (d.own_alpha.empty()) {
                d.own_alpha.reserve(d.vertices.size() + 1);
                for (const Vertex& v : d.vertices) d.own_alpha.push_back(v.color.a);
                d.own_alpha.push_back(d.rounded_rect.color.a);
            }
            d.folded = factors_[i];
            for (size_t k = 0; k < d.vertices.size(); ++k) d.vertices[k].color.a = d.own_alpha[k] * d.folded;
            d.rounded_rect.color.a = d.own_alpha.back() * d.folded;
            if (d.folded == 1) d.own_alpha.clear();
            d.version = next_draw_version_++;
        }
    }

    void begin_opacity_group(float opacity) override {
        Draw d;
        d.kind = WEVA_DRAW_BEGIN_OPACITY_GROUP;
        d.group_opacity = opacity;
        d.version = next_draw_version_++;
        draws.push_back(std::move(d));
    }
    void end_opacity_group() override {
        Draw d;
        d.kind = WEVA_DRAW_END_OPACITY_GROUP;
        d.version = next_draw_version_++;
        draws.push_back(std::move(d));
    }

    void filter_backdrop(const std::vector<Vertex>& v, const std::vector<uint32_t>& i,
                         const BackdropEffect& effect) override {
        Draw d;
        d.kind = WEVA_DRAW_BACKDROP_FILTER;
        d.vertices = v;
        d.indices = i;
        d.backdrop = effect;
        // Clipped into the shape the same way geometry is, so a host that
        // cannot scissor still confines the effect correctly.
        if (scissor_ && !inside_scissor(d.vertices)) {
            Mesh clipped;
            clip_triangles(d.vertices, d.indices,
                           Rect(scissor_->x, scissor_->y, scissor_->width, scissor_->height),
                           &clipped);
            if (clipped.empty()) return;
            d.vertices = std::move(clipped.vertices);
            d.indices = std::move(clipped.indices);
        }
        d.scissor = scissor_;
        d.version = next_draw_version_++;
        draws.push_back(std::move(d));
    }

    TextureHandle load_texture(std::string_view, Vec2i* out_size) override {
        if (out_size) *out_size = {0, 0};
        return {};
    }
    TextureHandle generate_texture(const std::vector<uint8_t>& rgba, Vec2i size) override {
        if (size.x <= 0 || size.y <= 0) return {};
        // Texture ids are never reused within a document: the host caches
        // uploads by id across frames, and the atlas outlives any one frame.
        // Geometry ids restart with every frame; textures must not.
        const TextureHandle h{next_texture_++};
        textures[h.id] = {rgba, size};
        return h;
    }
    // The host reads pixels only after the update returns, so an id can be
    // issued before its pixels exist. See RenderInterface::reserve_texture.
    TextureHandle reserve_texture(Vec2i size) override {
        if (size.x <= 0 || size.y <= 0) return {};
        const TextureHandle h{next_texture_++};
        textures[h.id] = {std::vector<uint8_t>(), size};
        return h;
    }
    void fill_texture(TextureHandle t, std::vector<uint8_t>&& rgba) override {
        const auto it = textures.find(t.id);
        if (it == textures.end()) return;
        // The host reads width * height texels whatever the job produced.
        const Vec2i size = it->second.second;
        rgba.resize(static_cast<size_t>(size.x) * size.y * 4, 0);
        it->second.first = std::move(rgba);
    }
    void release_texture(TextureHandle t) override {
        if (defer_releases) {
            // Published pixels stay readable until the next update. Held
            // like the texture a backend swap retires, freed at begin_frame.
            auto node = textures.extract(t.id);
            if (!node.empty()) retired_textures_.insert(std::move(node));
            return;
        }
        textures.erase(t.id);
    }
    // Set around releases made BETWEEN updates, by entry points the host
    // may call while still reading the last frame's weva_texture views.
    bool defer_releases = false;
    // C ABI pixel views remain valid until the next update, including across
    // repeated renderer registrations. Transfer nodes without copying pixels
    // before the old renderer releases its handles; begin_frame retires them.
    void retain_published_textures() { retired_textures_.merge(textures); }
    void set_blend_mode(BlendMode mode) override { blend_ = static_cast<int32_t>(mode); }
    void set_scissor(const Recti* r) override {
        if (r) scissor_ = *r;
        else scissor_.reset();
    }

    std::vector<Draw> draws;
    std::map<uint64_t, std::pair<std::vector<uint8_t>, Vec2i>> textures;

private:
    decltype(textures) retired_textures_;
    struct Range { size_t begin = 0, end = 0; uint64_t version = 0; };
    const BoxTree* tree_ = nullptr;
    TextureCache* texture_cache_ = nullptr;
    uint64_t input_serial_ = 0, atlas_id_ = 0, replaced_atlas_id_ = 0;
    uint64_t next_draw_version_ = 1;
    bool same_atlas_ = false;
    const GlyphAtlas* prepared_atlas_ = nullptr;
    uint64_t prepared_slot_version_ = 0;
    bool same_glyph_slots_ = false;
    bool glyph_slots_moved_ = false;
    std::vector<uint64_t> input_versions_;
    std::vector<bool> track_inputs_, glyphs_skipped_;
    std::unordered_map<BoxId, PaintReplayInputs> boundary_inputs_;
    std::vector<Range> ranges_, previous_ranges_;
    std::vector<Draw> previous_draws_;
    std::vector<size_t> open_groups_;
    std::vector<float> factors_;
    struct Shape { float x0, y0, x1, y1; };
    std::vector<Shape> shapes_;

    // Whether nothing drawn between two group boundaries covers anything else
    // drawn there. Only shapes that say so cheaply are read: described boxes
    // and lists of quads, which is what fills, images and glyph runs are.
    bool shapes_are_apart(size_t begin, size_t end) {
        uint64_t content = 1469598103934665603ull;
        for (size_t i = begin + 1; i < end; ++i) content = (content ^ draws[i].version) * 1099511628211ull;
        Draw& group = draws[begin];
        if (group.checked == content) return group.apart;
        group.checked = content;
        group.apart = false;
        constexpr size_t kMostShapes = 256;
        shapes_.clear();
        for (size_t i = begin + 1; i < end; ++i) {
            const Draw& d = draws[i];
            if (d.omitted) continue;
            if (d.blend != WEVA_BLEND_NORMAL) return false;
            const bool described = d.kind == WEVA_DRAW_ROUNDED_RECT;
            if (!described && d.kind != WEVA_DRAW_GEOMETRY) return false;
            const size_t n = d.vertices.size(), quads = n / 4;
            if (!described && (n % 4 || d.indices.size() != quads * 6)) return false;
            if (shapes_.size() + (described ? 1 : quads) > kMostShapes) return false;
            const size_t per_shape = described ? n : 4;
            for (size_t v = 0; v < n; v += per_shape) {
                if (!described) {
                    const uint32_t* index = &d.indices[v / 4 * 6];
                    for (size_t k = 0; k < 6; ++k) if (index[k] < v || index[k] >= v + 4) return false;
                }
                Shape s{d.vertices[v].position.x, d.vertices[v].position.y,
                        d.vertices[v].position.x, d.vertices[v].position.y};
                for (size_t k = v + 1; k < v + per_shape; ++k) {
                    const Vec2 p = d.vertices[k].position;
                    s.x0 = std::min(s.x0, p.x); s.x1 = std::max(s.x1, p.x);
                    s.y0 = std::min(s.y0, p.y); s.y1 = std::max(s.y1, p.y);
                }
                shapes_.push_back(s);
            }
        }
        std::sort(shapes_.begin(), shapes_.end(), [](const Shape& a, const Shape& b) { return a.x0 < b.x0; });
        // Less than a hundredth of a pixel is rounding, not an overlap.
        constexpr float kTouching = 0.01f;
        for (size_t i = 0; i < shapes_.size(); ++i) {
            const Shape& a = shapes_[i];
            for (size_t k = i + 1; k < shapes_.size() && shapes_[k].x0 < a.x1 - kTouching; ++k) {
                if (shapes_[k].y0 < a.y1 - kTouching && a.y0 < shapes_[k].y1 - kTouching) return false;
            }
        }
        return group.apart = true;
    }
    void invalidate_subtree(BoxId id, const std::vector<BoxId>* retained = nullptr) {
        if (retained && std::find(retained->begin(), retained->end(), id) != retained->end()) return;
        input_versions_[id] = input_serial_;
        for (BoxId c : tree_->children(id)) invalidate_subtree(c, retained);
    }
    void relocate_ranges(BoxId id, size_t old_start, size_t new_start) {
        if (static_cast<size_t>(id) < previous_ranges_.size()) {
            const Range& old = previous_ranges_[id];
            if (old.version) ranges_[id] = {old.begin - old_start + new_start,
                                           old.end - old_start + new_start, old.version};
        }
        for (BoxId c : tree_->children(id)) relocate_ranges(c, old_start, new_start);
    }
    // True when every vertex is within the scissor, so clipping would return
    // the triangles unchanged. The margin covers the coverage ramp a feathered
    // edge carries past its nominal bounds.
    bool inside_scissor(const std::vector<Vertex>& v) const {
        if (!scissor_) return true;
        const float x0 = static_cast<float>(scissor_->x) - 1;
        const float y0 = static_cast<float>(scissor_->y) - 1;
        const float x1 = static_cast<float>(scissor_->x + scissor_->width) + 1;
        const float y1 = static_cast<float>(scissor_->y + scissor_->height) + 1;
        for (const Vertex& vert : v) {
            if (vert.position.x < x0 || vert.position.x > x1 || vert.position.y < y0 ||
                vert.position.y > y1) {
                return false;
            }
        }
        return true;
    }

    std::map<uint64_t, std::pair<std::vector<Vertex>, std::vector<uint32_t>>> geometry_;
    uint64_t next_ = 1;
    uint64_t next_texture_ = 1;
    std::optional<Recti> scissor_;
    int32_t blend_ = WEVA_BLEND_NORMAL;
};

}   // namespace weva
