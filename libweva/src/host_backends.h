#pragma once
#include "weva/font_interface.h"
#include "weva/render_interface.h"
#include "weva_c.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace weva {

// ---- Host backend adapters ----------------------------------------------
//
// Each forwards to a C function-pointer table, and each falls back to the
// built-in behaviour when the host left a function null. That is what lets a
// host adopt the tables incrementally: a partially filled table degrades
// rather than crashing, which is the same contract the optional methods on the
// C++ interface already have.

class HostRenderBackend : public RenderInterface {
public:
    bool unsupported_opacity_group = false;
    HostRenderBackend(const weva_render_backend& table, RenderInterface* fallback)
        : t_(table), fallback_(fallback) {}

    void begin_opacity_group(float opacity) override {
        if (t_.begin_opacity_group && t_.end_opacity_group) t_.begin_opacity_group(t_.user_data, opacity);
        else unsupported_opacity_group = true;
    }
    void end_opacity_group() override {
        if (t_.begin_opacity_group && t_.end_opacity_group) t_.end_opacity_group(t_.user_data);
    }

    GeometryHandle compile_geometry(const std::vector<Vertex>& v,
                                    const std::vector<uint32_t>& i) override {
        if (!t_.compile_geometry) return fallback_->compile_geometry(v, i);
        // Vertex and weva_vertex are the same eight floats in the same order,
        // which is what lets the host read the buffer with no conversion pass.
        static_assert(sizeof(Vertex) == sizeof(weva_vertex), "vertex layout must match the ABI");
        return GeometryHandle{t_.compile_geometry(t_.user_data,
                                                  reinterpret_cast<const weva_vertex*>(v.data()),
                                                  v.size(), i.data(), i.size())};
    }
    void render_geometry(GeometryHandle g, Vec2 tr, TextureHandle tex) override {
        if (!t_.render_geometry) { fallback_->render_geometry(g, tr, tex); return; }
        t_.render_geometry(t_.user_data, g.id, tr.x, tr.y, tex.id);
    }
    void release_geometry(GeometryHandle g) override {
        if (!t_.release_geometry) { fallback_->release_geometry(g); return; }
        t_.release_geometry(t_.user_data, g.id);
    }
    TextureHandle load_texture(std::string_view path, Vec2i* out_size) override {
        if (!t_.load_texture) return fallback_->load_texture(path, out_size);
        const std::string p(path);
        int32_t w = 0, h = 0;
        const uint64_t id = t_.load_texture(t_.user_data, p.c_str(), &w, &h);
        if (out_size) *out_size = {w, h};
        return TextureHandle{id};
    }
    TextureHandle generate_texture(const std::vector<uint8_t>& rgba, Vec2i size) override {
        if (!t_.generate_texture) return fallback_->generate_texture(rgba, size);
        return TextureHandle{t_.generate_texture(t_.user_data, rgba.data(), size.x, size.y)};
    }
    void release_texture(TextureHandle t) override {
        if (!t_.release_texture) { fallback_->release_texture(t); return; }
        t_.release_texture(t_.user_data, t.id);
    }
    void set_scissor(const Recti* r) override {
        if (!t_.set_scissor) { fallback_->set_scissor(r); return; }
        if (r) t_.set_scissor(t_.user_data, 1, r->x, r->y, r->width, r->height);
        else t_.set_scissor(t_.user_data, 0, 0, 0, 0, 0);
    }

private:
    weva_render_backend t_;
    RenderInterface* fallback_;
};

class HostFontBackend : public FontInterface {
    struct ProfileBucket { double ms = 0; size_t calls = 0, hits = 0; };
    struct ProfileScope {
        using Clock = std::chrono::steady_clock;
        ProfileBucket* bucket;
        Clock::time_point start;
        ProfileScope(ProfileBucket& b, bool enabled) : bucket(enabled ? &b : nullptr) {
            if (bucket) { ++bucket->calls; start = Clock::now(); }
        }
        ~ProfileScope() {
            if (bucket) bucket->ms += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        }
        void hit() { if (bucket) ++bucket->hits; }
    };
public:
    HostFontBackend(const weva_font_backend& table, FontInterface* fallback)
        : t_(table), fallback_(fallback) {}
    ~HostFontBackend() override { log_shape_cache("destroy"); }
    // weva_document_set_font_leading_rounding: a synthetic face compared with
    // the oracle's arithmetic keeps its fractional half-leading.
    bool rounds_line_leading() const override { return rounds_leading_; }
    void set_rounds_leading(bool rounds) { rounds_leading_ = rounds; }
    bool rounds_leading_ = true;

    bool positions_subpixel() const override { return positions_subpixel_; }
    void set_positions_subpixel(bool enabled) { positions_subpixel_ = enabled; }

    void set_glyph_preparer(weva_prepare_glyphs_fn prepare) { prepare_glyphs_ = prepare; }
    bool prepares_glyphs() const override { return prepare_glyphs_ != nullptr; }
    void prepare_glyphs(const GlyphRasterRequest* requests, size_t count) override {
        if (!prepare_glyphs_ || preparation_status != WEVA_OK) return;
        std::array<weva_glyph_request, 256> batch{};
        for (size_t start = 0; start < count; start += batch.size()) {
            const size_t size = std::min(batch.size(), count - start);
            for (size_t i = 0; i < size; ++i) {
                const auto& request = requests[start + i];
                batch[i] = {request.face.id, request.glyph, request.px};
            }
            preparation_status = prepare_glyphs_(t_.user_data, batch.data(), size);
            if (preparation_status != WEVA_OK) return;
        }
    }
    weva_status preparation_status = WEVA_OK;
    bool positions_subpixel_ = false;

    void profile_lap(const char* stage) {
        if (!profile_enabled_) return;
        static constexpr const char* names[] = {"face", "glyph-index", "glyph-metrics", "raster", "variant", "shape"};
        for (size_t i = 0; i < 6; ++i) {
            auto& b = profile_[i];
            if (b.calls) std::fprintf(stderr, "    font part: %s %-13s %.3f ms; %zu calls, %zu cache hits\n",
                stage, names[i], b.ms, b.calls, b.hits);
            b = {};
        }
    }

    bool set_shaper(weva_shape_glyphs_fn shape) {
        if (shape == positioned_shape_) return false;
        positioned_shape_ = shape;
        log_shape_cache("before_shaper_reset");
        newest_shape_ = oldest_shape_ = nullptr;
        shaped_.clear();
        shaped_bytes_ = 0;
        log_shape_cache("after_shaper_reset");
        return true;
    }

    FaceHandle load_face(const std::vector<uint8_t>& ttf, int index) override {
        if (!t_.load_face) return fallback_->load_face(ttf, index);
        return FaceHandle{t_.load_face(t_.user_data, ttf.data(), ttf.size(), index)};
    }
    bool face_metrics(FaceHandle face, double px, FaceMetrics* out) override {
        if (!t_.face_metrics) return fallback_->face_metrics(face, px, out);
        if (!out) return false;
        ProfileScope profile(profile_[0], profile_enabled_);

        // Memoised on (face, size), which is a handful of pairs for a whole
        // page -- a document uses a few font sizes, not a few thousand.
        //
        // Layout asks constantly: line_height, ascent and descent are three
        // separate entry points and each one calls this, so every box that
        // needs a line height costs a round trip into the host. On
        // layout-stress that is 6,926 boxes an update, every update, for a
        // value that depends on nothing but the face and the size.
        const uint64_t key = (face.id << 20) ^ static_cast<uint64_t>(px_key(px));
        const auto hit = face_metrics_.find(key);
        if (hit != face_metrics_.end() && hit->second.face == face.id &&
            hit->second.px_key == px_key(px)) {
            profile.hit();
            *out = hit->second.metrics;
            return hit->second.ok;
        }

        *out = {};
        const int32_t ok = t_.face_metrics(t_.user_data, face.id, px, &out->ascent,
                                           &out->descent, &out->line_gap);
        out->units_per_em = px;
        if (face_metrics_.size() >= kFaceMetricsCacheMax) face_metrics_.clear();
        face_metrics_[key] = FaceEntry{face.id, px_key(px), *out, ok != 0};
        return ok != 0;
    }
    bool glyph_index(FaceHandle face, uint32_t cp, uint32_t* out) override {
        if (!t_.glyph_index) return fallback_->glyph_index(face, cp, out);
        ProfileScope profile(profile_[1], profile_enabled_);
        return t_.glyph_index(t_.user_data, face.id, cp, out) != 0;
    }
    bool glyph_metrics(FaceHandle face, uint32_t glyph, double px, GlyphMetrics* out) override {
        if (!t_.glyph_metrics) return fallback_->glyph_metrics(face, glyph, px, out);
        if (!out) return false;
        ProfileScope profile(profile_[2], profile_enabled_);
        *out = {};
        return t_.glyph_metrics(t_.user_data, face.id, glyph, px, &out->advance,
                                &out->bearing_x, &out->bearing_y, &out->width,
                                &out->height) != 0;
    }
    bool rasterize(FaceHandle face, uint32_t glyph, double px, RenderMode mode,
                   Bitmap* out) override {
        if (!t_.rasterize) return fallback_->rasterize(face, glyph, px, mode, out);
        // The table has no SDF entry point; a host wanting SDF supplies it
        // through the alpha path with its own convention, so asking for SDF
        // here is refused rather than silently answered with coverage.
        if (mode != RenderMode::Alpha8 || !out) return false;
        ProfileScope profile(profile_[3], profile_enabled_);
        weva_glyph_bitmap bmp{};
        if (!t_.rasterize(t_.user_data, face.id, glyph, px, &bmp)) return false;
        out->width = bmp.width;
        out->height = bmp.height;
        const size_t n = static_cast<size_t>(std::max(0, bmp.width)) *
                         static_cast<size_t>(std::max(0, bmp.height));
        // Copied here, so the host's buffer need only live for the call.
        out->data.assign(bmp.alpha, bmp.alpha ? bmp.alpha + n : bmp.alpha);
        if (!bmp.alpha) out->data.assign(n, 0);
        out->is_color = false;
        out->rgba.clear();
        if (bmp.rgba) {
            out->is_color = true;
            out->rgba.assign(bmp.rgba, bmp.rgba + 4 * n);
            if (!bmp.alpha) {
                for (size_t i = 0; i < n; ++i) out->data[i] = bmp.rgba[4 * i + 3];
            }
        }
        return true;
    }
    FaceHandle variant(FaceHandle face, int weight, bool italic) override {
        if (!t_.variant) return face;
        ProfileScope profile(profile_[4], profile_enabled_);
        const uint64_t v = t_.variant(t_.user_data, face.id, weight, italic ? 1 : 0);
        return v ? FaceHandle{v} : face;
    }
    void shape(FaceHandle face, std::string_view utf8, double px,
               std::vector<ShapedGlyph>* out) override {
        if (!positioned_shape_ && !t_.shape) { fallback_->shape(face, utf8, px, out); return; }
        if (!out) return;
        ProfileScope profile(profile_[5], profile_enabled_);
        out->clear();

        // Memoised, because the same run is shaped over and over.
        //
        // Layout shapes it to measure, paint shapes it again to place the
        // glyphs, and an ANIMATED page does both on every frame for text that
        // has not changed. On the hud sample that was paint spending 1.5ms a
        // frame inside shape() alone, plus whatever layout asked for.
        //
        // Every call also crosses the host boundary TWICE -- once to size the
        // result, once to fill it -- and in the Godot host each of those
        // builds a TextServer buffer and reads a Dictionary per glyph back
        // out. That is the cost being avoided, not the arithmetic.
        //
        // Sound because a shaper is a pure function of (face, text, size): the
        // face id identifies an immutable face, and nothing else in the call
        // can change the answer.
        const uint64_t key = shape_key(face.id, utf8, px);
        const auto hit = shaped_.find(key);
        if (hit != shaped_.end() && hit->second.px_key == px_key(px) &&
            hit->second.face == face.id && hit->second.text == utf8) {
            profile.hit();
            touch_shape(hit->second);
            *out = hit->second.glyphs;
            return;
        }
        // Sized with one call, filled with a second — the same two-call shape
        // the text accessor uses, so a host implements one pattern.
        if (positioned_shape_) {
            const size_t n = positioned_shape_(t_.user_data, face.id, utf8.data(), utf8.size(),
                                                px, nullptr, 0);
            if (n == 0) return;
            std::vector<weva_shaped_glyph> glyphs(n);
            const size_t got = positioned_shape_(t_.user_data, face.id, utf8.data(), utf8.size(),
                                                  px, glyphs.data(), glyphs.size());
            out->reserve(std::min(n, got));
            for (size_t i = 0; i < std::min(n, got); ++i) {
                const auto& src = glyphs[i];
                ShapedGlyph g;
                g.glyph = src.glyph;
                g.cluster = src.cluster;
                g.x_advance = src.x_advance;
                g.y_advance = src.y_advance;
                g.x_offset = src.x_offset;
                g.y_offset = src.y_offset;
                out->push_back(g);
            }
        } else {
            const size_t n = t_.shape(t_.user_data, face.id, utf8.data(), utf8.size(), px, nullptr,
                                      nullptr, nullptr, 0);
            if (n == 0) return;
            std::vector<uint32_t> glyphs(n), clusters(n);
            std::vector<double> advances(n);
            const size_t got = t_.shape(t_.user_data, face.id, utf8.data(), utf8.size(), px,
                                        glyphs.data(), advances.data(), clusters.data(), n);
            const size_t count = got < n ? got : n;
            out->reserve(count);
            for (size_t i = 0; i < count; ++i) {
                ShapedGlyph g;
                g.glyph = glyphs[i];
                g.x_advance = advances[i];
                g.cluster = clusters[i];
                out->push_back(g);
            }
        }

        // A changing counter/name must not flush the hot labels around it.
        // References to unordered_map values survive rehash, so intrusive LRU
        // links need no separate allocation or scan on a cache hit/insertion.
        if (utf8.size() >= kShapeCacheBytes ||
            out->size() > kShapeCacheBytes / sizeof(ShapedGlyph)) return;
        const auto collision = shaped_.find(key);
        if (collision != shaped_.end()) {
            shaped_bytes_ -= shape_bytes(collision->second);
            unlink_shape(collision->second);
            shaped_.erase(collision);
        }
        Shaped entry;
        entry.key = key;
        entry.face = face.id;
        entry.px_key = px_key(px);
        entry.text.assign(utf8);
        entry.glyphs = *out;
        // A count limit alone lets long changing labels retain many megabytes.
        // Oversized runs still shape correctly, but do not evict the entire
        // working set just to retain a result larger than the payload budget.
        if (entry.text.capacity() >= kShapeCacheBytes ||
            entry.glyphs.capacity() > kShapeCacheBytes / sizeof(ShapedGlyph)) return;
        const size_t bytes = shape_bytes(entry);
        if (bytes > kShapeCacheBytes) return;
        while (!shaped_.empty() && (shaped_.size() >= kShapeCacheMax ||
               shaped_bytes_ > kShapeCacheBytes - bytes)) {
            const bool log_eviction = memory_log_enabled_ && shape_insertions_ % 256 == 255;
            if (log_eviction) log_shape_cache("before_lru_eviction");
            const auto oldest_key = oldest_shape_->key;
            shaped_bytes_ -= shape_bytes(*oldest_shape_);
            unlink_shape(*oldest_shape_);
            shaped_.erase(oldest_key);
            if (log_eviction) log_shape_cache("after_lru_eviction");
        }
        auto inserted = shaped_.emplace(key, std::move(entry));
        shaped_bytes_ += bytes;
        touch_shape(inserted.first->second);
        if (memory_log_enabled_ && ++shape_insertions_ % 256 == 0) log_shape_cache("checkpoint");
    }

private:
    // Size is part of the key: the same word at 11px and 14px shapes to
    // different advances, and folding them together would be a subtle,
    // size-dependent wrongness rather than an obvious one.
    static int64_t px_key(double px) { return static_cast<int64_t>(std::llround(px * 1024.0)); }

    static uint64_t shape_key(uint64_t face, std::string_view text, double px) {
        uint64_t h = 1469598103934665603ULL;
        const auto mix = [&h](uint64_t v) { h = (h ^ v) * 1099511628211ULL; };
        mix(face);
        for (const char c : text) mix(static_cast<unsigned char>(c));
        mix(static_cast<uint64_t>(px_key(px)));
        return h;
    }

    struct Shaped {
        uint64_t key = 0;
        Shaped* newer = nullptr;
        Shaped* older = nullptr;
        uint64_t face = 0;
        int64_t px_key = 0;
        std::string text;
        std::vector<ShapedGlyph> glyphs;
    };
    static constexpr size_t kShapeCacheMax = 4096;
    // Per document payload bound; map nodes/buckets and allocator overhead are
    // separately bounded by the entry limit. This is not a process-memory cap.
    static constexpr size_t kShapeCacheBytes = 4 * 1024 * 1024;
    static size_t shape_bytes(const Shaped& entry) {
        return sizeof(Shaped) + entry.text.capacity() + 1 +
               entry.glyphs.capacity() * sizeof(ShapedGlyph);
    }
    size_t shaped_bytes_ = 0;
    std::unordered_map<uint64_t, Shaped> shaped_;
    Shaped* newest_shape_ = nullptr;
    Shaped* oldest_shape_ = nullptr;
    size_t shape_insertions_ = 0; // Diagnostic cadence only, not a cache key.

    void unlink_shape(Shaped& entry) {
        if (entry.newer) entry.newer->older = entry.older;
        else if (newest_shape_ == &entry) newest_shape_ = entry.older;
        if (entry.older) entry.older->newer = entry.newer;
        else if (oldest_shape_ == &entry) oldest_shape_ = entry.newer;
        entry.newer = entry.older = nullptr;
    }
    void touch_shape(Shaped& entry) {
        if (newest_shape_ == &entry) return;
        unlink_shape(entry);
        entry.older = newest_shape_;
        if (newest_shape_) newest_shape_->newer = &entry;
        else oldest_shape_ = &entry;
        newest_shape_ = &entry;
    }

    // Explicit diagnostic only: never scan retained runs on ordinary frames.
    // Capacities describe cache payload, not allocator commitment or RSS. String
    // capacity includes inline storage; map nodes and allocator overhead are not
    // included. Backend identity distinguishes concurrently live documents.
    void log_shape_cache(const char* event) const {
        if (!memory_log_enabled_) return;
        size_t text_capacity = 0, glyph_capacity = 0;
        for (const auto& item : shaped_) {
            text_capacity += item.second.text.capacity() + 1;
            glyph_capacity += item.second.glyphs.capacity() * sizeof(ShapedGlyph);
        }
        std::fprintf(stderr, "WEVA_SHAPE_CACHE {\"event\":\"%s\",\"backend\":\"%p\","
            "\"entries\":%zu,\"text_capacity_bytes\":%zu,\"glyph_capacity_bytes\":%zu,"
            "\"entry_storage_bytes\":%zu,\"bucket_count\":%zu}\n",
            event, static_cast<const void*>(this), shaped_.size(), text_capacity,
            glyph_capacity, shaped_.size() * sizeof(Shaped), shaped_.bucket_count());
    }

    struct FaceEntry {
        uint64_t face = 0;
        int64_t px_key = 0;
        FaceMetrics metrics;
        bool ok = false;
    };
    // Small on purpose: a page's distinct (face, size) pairs number in the
    // tens. If this ever fills, something is generating sizes rather than
    // using them.
    static constexpr size_t kFaceMetricsCacheMax = 512;
    std::unordered_map<uint64_t, FaceEntry> face_metrics_;

private:
    weva_font_backend t_;
    const bool profile_enabled_ = std::getenv("WEVA_STAGE_LOG") != nullptr;
    const bool memory_log_enabled_ = std::getenv("WEVA_FONT_CACHE_LOG") != nullptr;
    ProfileBucket profile_[6];
    weva_shape_glyphs_fn positioned_shape_ = nullptr;
    weva_prepare_glyphs_fn prepare_glyphs_ = nullptr;
    FontInterface* fallback_;
};

}   // namespace weva
