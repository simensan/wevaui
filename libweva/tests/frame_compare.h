// The control every incremental test shares: a published frame flattened so it
// can be compared, and the same document computed from nothing.
#pragma once
#include "weva_c.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

inline weva_config config(int w = 400, int h = 300) {
    weva_config c{};
    c.viewport_width = w;
    c.viewport_height = h;
    c.use_user_agent_stylesheet = 1;
    return c;
}

// The whole published frame, flattened, so two documents can be compared
// without caring how the draws were produced.
struct Frame {
    struct Draw {
        std::vector<float> vertices;
        std::vector<uint32_t> indices;
        std::vector<double> effect;
        int32_t kind = 0;
        int32_t scissor[5] = {0, 0, 0, 0, 0};
        // Texture IDS are deliberately absent: they are handles, and an
        // incremental pass legitimately reuses one where a fresh document
        // mints a new number. What must match is the PIXELS, compared below.
        std::vector<uint8_t> texels;
        int32_t tex_w = 0, tex_h = 0;
    };
    std::vector<Draw> draws;

    // Says WHERE two frames part company. A bare pass/fail here would only
    // report that an incremental update was wrong, which is the least useful
    // half of what a failure knows.
    std::string diff(const Frame& o) const {
        char buf[256];
        if (draws.size() != o.draws.size()) {
            std::snprintf(buf, sizeof(buf), "draw count %zu vs %zu", draws.size(), o.draws.size());
            return buf;
        }
        for (size_t i = 0; i < draws.size(); ++i) {
            const Draw& a = draws[i];
            const Draw& b = o.draws[i];
            const char* what = nullptr;
            if (a.kind != b.kind) what = "kind";
            else if (a.vertices.size() != b.vertices.size()) what = "vertex count";
            else if (a.vertices != b.vertices) {
                for (size_t v = 0; v < a.vertices.size(); ++v) {
                    if (a.vertices[v] == b.vertices[v]) continue;
                    std::snprintf(buf, sizeof(buf), "draw %zu of %zu: vertex field %zu differs: %.17g vs %.17g",
                        i, draws.size(), v, static_cast<double>(a.vertices[v]), static_cast<double>(b.vertices[v]));
                    return buf;
                }
                what = "vertex data";
            }
            else if (a.indices != b.indices) what = "indices";
            else if (a.effect != b.effect) what = "effect parameters";
            else if (a.tex_w != b.tex_w || a.tex_h != b.tex_h) what = "texture size";
            else if (a.texels != b.texels) what = "texture pixels";
            else {
                for (int k = 0; k < 5; ++k) {
                    if (a.scissor[k] != b.scissor[k]) what = "scissor";
                }
            }
            if (!what) continue;
            std::snprintf(buf, sizeof(buf), "draw %zu of %zu: %s differs", i, draws.size(), what);
            return buf;
        }
        return {};
    }

    bool operator!=(const Frame& o) const { return !(*this == o); }

    bool operator==(const Frame& o) const {
        if (draws.size() != o.draws.size()) return false;
        for (size_t i = 0; i < draws.size(); ++i) {
            const Draw& a = draws[i];
            const Draw& b = o.draws[i];
            if (a.vertices != b.vertices || a.indices != b.indices || a.kind != b.kind) return false;
            if (a.effect != b.effect) return false;
            for (int k = 0; k < 5; ++k) {
                if (a.scissor[k] != b.scissor[k]) return false;
            }
            if (a.tex_w != b.tex_w || a.tex_h != b.tex_h || a.texels != b.texels) return false;
        }
        return true;
    }
};

inline Frame capture(weva_document_t d) {
    Frame f;
    size_t texture_count = 0;
    const weva_texture* textures = weva_document_textures(d, &texture_count);
    size_t count = 0;
    const weva_draw* draws = weva_document_draws(d, &count);
    for (size_t i = 0; i < count; ++i) {
        const weva_draw& s = draws[i];
        Frame::Draw t;
        for (size_t v = 0; v < s.vertex_count; ++v) {
            const weva_vertex& vert = s.vertices[v];
            t.vertices.insert(t.vertices.end(),
                              {vert.x, vert.y, vert.u, vert.v, vert.r, vert.g, vert.b, vert.a});
        }
        t.indices.assign(s.indices, s.indices + s.index_count);
        t.kind = s.kind;
        if (s.kind == WEVA_DRAW_BACKDROP_FILTER) {
            t.effect.push_back(s.backdrop.blur_radius);
            for (float v : s.backdrop.color_matrix) t.effect.push_back(v);
            for (float v : s.backdrop.color_offset) t.effect.push_back(v);
            t.effect.push_back(s.backdrop.color_alpha);
        } else if (s.kind == WEVA_DRAW_ROUNDED_RECT) {
            const auto& r = s.rounded_rect;
            t.effect = {r.x, r.y, r.width, r.height, r.r, r.g, r.b, r.a};
            for (const auto& corner : r.radii) for (double v : corner) t.effect.push_back(v);
        }
        t.scissor[0] = s.scissor_x;
        t.scissor[1] = s.scissor_y;
        t.scissor[2] = s.scissor_width;
        t.scissor[3] = s.scissor_height;
        t.scissor[4] = s.has_scissor;
        if (s.texture_id != 0) {
            for (size_t k = 0; k < texture_count; ++k) {
                if (textures[k].id != s.texture_id) continue;
                t.tex_w = textures[k].width;
                t.tex_h = textures[k].height;
                const size_t n = static_cast<size_t>(t.tex_w) * t.tex_h * 4;
                t.texels.assign(textures[k].rgba, textures[k].rgba + n);
                break;
            }
        }
        f.draws.push_back(std::move(t));
    }
    return f;
}

// The control: the same document, computed from nothing.
//
// "From nothing" has one deliberate exception. The glyph atlas lives for the
// life of a document and packs each glyph where it first appears, so two
// documents that have SEEN different text pack the same glyph at different
// texels and their text quads carry different uvs -- both correct. So the
// control replays the base document first, putting the same glyphs in the
// atlas in the same order, and only then loads it again to force the whole
// pipeline. A reload resets the styles and the elements, so the update that
// follows computes everything except the atlas afresh.
template <typename F>
Frame build(const char* html, const char* css, F&& setup) {
    weva_config c = config();
    weva_document_t d = weva_document_create(&c);
    weva_document_add_css(d, css, std::strlen(css));
    weva_document_load_html(d, html, std::strlen(html));
    weva_document_update(d, 0);
    weva_document_load_html(d, html, std::strlen(html));
    setup(d);
    weva_document_update(d, 0);
    const Frame f = capture(d);
    weva_document_destroy(d);
    return f;
}

// Positions, colours and topology, with the uvs left out: for the cases where
// the two documents have legitimately seen different text, which is exactly
// where the atlas cannot be compared.
inline bool same_geometry(const Frame& a, const Frame& b) {
    if (a.draws.size() != b.draws.size()) return false;
    for (size_t i = 0; i < a.draws.size(); ++i) {
        const Frame::Draw& x = a.draws[i];
        const Frame::Draw& y = b.draws[i];
        if (x.indices != y.indices || x.kind != y.kind) return false;
        if (x.vertices.size() != y.vertices.size()) return false;
        // Eight floats a vertex: x, y, u, v, r, g, b, a. Skip u and v.
        for (size_t v = 0; v < x.vertices.size(); ++v) {
            if (v % 8 == 2 || v % 8 == 3) continue;
            if (x.vertices[v] != y.vertices[v]) return false;
        }
    }
    return true;
}
