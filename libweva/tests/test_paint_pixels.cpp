#include "check.h"
#include "weva/software_renderer.h"
#include "weva_c.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <array>
#include <vector>

using namespace weva;

// Whole pages through the C ABI and the software renderer, compared with the
// pixels Chrome shows for the same markup. A draw list compared with another
// draw list of the engine's own agrees with itself when both are wrong.

namespace {

// 2x2: red green / blue white.
const uint8_t k_quad_png[] = {
    137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82,
    0, 0, 0, 2, 0, 0, 0, 2, 8, 6, 0, 0, 0, 114, 182, 13,
    36, 0, 0, 0, 18, 73, 68, 65, 84, 120, 156, 99, 248, 207, 192, 240,
    31, 12, 129, 52, 24, 0, 0, 73, 200, 9, 247, 249, 171, 182, 13, 0,
    0, 0, 0, 73, 69, 78, 68, 174, 66, 96, 130,
};

struct Page {
    weva_document_t doc = nullptr;
    int width, height;
    std::vector<uint8_t> pixels;

    explicit Page(const std::string& body, int w = 400, int h = 300,
                  const weva_font_backend* font = nullptr)
        : width(w), height(h) {
        weva_config cfg{};
        cfg.viewport_width = w;
        cfg.viewport_height = h;
        cfg.use_user_agent_stylesheet = 1;
        doc = weva_document_create(&cfg);
        weva_document_set_asset_reader(doc, [](void*, const char* path, uint8_t* buffer, size_t capacity) -> size_t {
            if (std::string(path).find("quad.png") == std::string::npos) return 0;
            if (buffer && capacity >= sizeof(k_quad_png)) std::memcpy(buffer, k_quad_png, sizeof(k_quad_png));
            return sizeof(k_quad_png);
        }, nullptr);
        if (font) weva_document_set_font_backend(doc, font, 1);
        const std::string css = "html,body{margin:0;background:#fff}";
        weva_document_add_css(doc, css.data(), css.size());
        weva_document_load_html(doc, body.data(), body.size());
        render();
    }
    ~Page() { weva_document_destroy(doc); }
    Page(const Page&) = delete;
    Page& operator=(const Page&) = delete;

    void render() {
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
        SoftwareRenderer r(width, height);
        r.clear(LinearColor::white());
        size_t count = 0;
        const weva_texture* textures = weva_document_textures(doc, &count);
        std::map<uint64_t, TextureHandle> ids;
        for (size_t i = 0; i < count; ++i) {
            const weva_texture& t = textures[i];
            ids[t.id] = r.generate_texture(
                std::vector<uint8_t>(t.rgba, t.rgba + static_cast<size_t>(t.width) * t.height * 4),
                {t.width, t.height});
        }
        const weva_draw* draws = weva_document_draws(doc, &count);
        for (size_t i = 0; i < count; ++i) {
            const weva_draw& d = draws[i];
            if (d.kind == WEVA_DRAW_BEGIN_OPACITY_GROUP) { r.begin_opacity_group(d.group_opacity); continue; }
            if (d.kind == WEVA_DRAW_END_OPACITY_GROUP) { r.end_opacity_group(); continue; }
            std::vector<Vertex> v(d.vertex_count);
            for (size_t k = 0; k < d.vertex_count; ++k) {
                const weva_vertex& s = d.vertices[k];
                v[k] = {{s.x, s.y}, {s.r, s.g, s.b, s.a}, {s.u, s.v}};
            }
            const Recti scissor{d.scissor_x, d.scissor_y, d.scissor_width, d.scissor_height};
            r.set_scissor(d.has_scissor ? &scissor : nullptr);
            r.set_blend_mode(static_cast<BlendMode>(d.blend_mode));
            r.render_mesh(std::move(v), std::vector<uint32_t>(d.indices, d.indices + d.index_count), {0, 0},
                          d.texture_id ? ids[d.texture_id] : TextureHandle{});
        }
        pixels = r.to_srgb_rgba();
    }
    // The id of the element at a point.
    std::string hit(double x, double y) const {
        char id[32] = "";
        weva_element_attribute(doc, weva_document_element_at(doc, x, y), "id", id, sizeof id);
        return id;
    }
    // The page is opaque, so the colour is all there is to a pixel.
    std::string at(int x, int y) const {
        const uint8_t* p = pixels.data() + (static_cast<size_t>(y) * width + x) * 4;
        return std::to_string(p[0]) + "," + std::to_string(p[1]) + "," + std::to_string(p[2]);
    }
    bool near(int x, int y, int r, int g, int b, int tolerance = 2) const {
        const uint8_t* p = pixels.data() + (static_cast<size_t>(y) * width + x) * 4;
        const bool ok = std::abs(p[0] - r) <= tolerance && std::abs(p[1] - g) <= tolerance &&
                        std::abs(p[2] - b) <= tolerance;
        if (!ok) std::printf("     pixel %d,%d is %s, Chrome %d,%d,%d\n", x, y, at(x, y).c_str(), r, g, b);
        return ok;
    }
};

// Glyphs that are blocks filling the em, plain for most letters and #ff8040
// texels for 'E'. `half` leaves the right half of a plain one empty.
weva_font_backend block_font(int* half = nullptr) {
    weva_font_backend font{};
    font.face_metrics = [](void*, uint64_t, double px, double* ascent, double* descent, double* gap) -> int32_t {
        *ascent = px;
        *descent = *gap = 0;
        return 1;
    };
    font.glyph_index = [](void*, uint64_t, uint32_t codepoint, uint32_t* glyph) -> int32_t {
        *glyph = codepoint;
        return 1;
    };
    font.glyph_metrics = [](void*, uint64_t, uint32_t, double px, double* advance, double* x, double* y,
                            int32_t* w, int32_t* h) -> int32_t {
        *advance = *y = px;
        *x = 0;
        *w = *h = static_cast<int32_t>(px);
        return 1;
    };
    font.user_data = half;
    font.rasterize = [](void* half, uint64_t, uint32_t glyph, double px, weva_glyph_bitmap* out) -> int32_t {
        static std::vector<uint8_t> coverage, rgba;
        const size_t n = static_cast<size_t>(px) * static_cast<size_t>(px);
        coverage.assign(n, 255);
        if (half)
            for (size_t i = 0; i < n; ++i) coverage[i] = i % static_cast<size_t>(px) < px / 2 ? 255 : 0;
        rgba.clear();
        for (size_t i = 0; i < n; ++i) rgba.insert(rgba.end(), {0xff, 0x80, 0x40, 0xff});
        out->width = out->height = static_cast<int32_t>(px);
        out->alpha = coverage.data();
        out->rgba = glyph == 'E' ? rgba.data() : nullptr;
        return 1;
    };
    font.shape = [](void*, uint64_t, const char* utf8, size_t length, double px, uint32_t* glyphs,
                    double* advances, uint32_t* clusters, size_t capacity) -> size_t {
        for (size_t i = 0; i < length && i < capacity; ++i) {
            glyphs[i] = static_cast<unsigned char>(utf8[i]);
            advances[i] = px;
            clusters[i] = static_cast<uint32_t>(i);
        }
        return length;
    };
    return font;
}

} // namespace

// `to <corner>`: the 50% line runs through the two neighbouring corners.
void test_gradient_corner_angles() {
    const Page p("<style>div{width:200px;height:50px;position:absolute;left:0}</style>"
                 "<div style='top:0;background:linear-gradient(to bottom right,#f00,#00f)'></div>"
                 "<div style='top:60px;background:linear-gradient(to top right,#f00,#00f)'></div>"
                 "<div style='top:120px;background:linear-gradient(to bottom left,#f00,#00f)'></div>"
                 "<div style='top:180px;background:linear-gradient(to top left,#f00,#00f)'></div>");
    CHECK(p.near(1, 1, 250, 0, 5));
    CHECK(p.near(198, 1, 125, 0, 130));
    CHECK(p.near(1, 48, 130, 0, 124));
    CHECK(p.near(198, 48, 4, 0, 250));
    CHECK(p.near(50, 25, 158, 0, 97));
    CHECK(p.near(1, 61, 131, 0, 125));
    CHECK(p.near(198, 61, 5, 0, 250));
    CHECK(p.near(1, 121, 125, 0, 131));
    CHECK(p.near(198, 121, 250, 0, 5));
    CHECK(p.near(1, 181, 5, 0, 250));
    CHECK(p.near(1, 228, 124, 0, 130));
}

// A colour filter applies once, in sRGB, whatever the box paints with.
void test_color_filters_on_every_paint_path() {
    const Page p("<style>div,img{width:40px;height:40px;position:absolute;top:0}.r{border-radius:8px}</style>"
                 "<div style='left:0;background:linear-gradient(#808080,#808080);filter:brightness(.5)'></div>"
                 "<div style='left:50px;background:linear-gradient(#ff8040,#ff8040);filter:invert(1)'></div>"
                 "<div style='left:100px;background:linear-gradient(#ff8040,#ff8040);filter:opacity(.5)'></div>"
                 "<div style='left:150px;background:linear-gradient(#ff8040,#ff8040);filter:grayscale(1)'></div>"
                 "<div class=r style='left:200px;background:#808080;filter:brightness(.5)'></div>"
                 "<div class=r style='left:250px;background:#808080;border:1px solid #808080;"
                 "box-sizing:border-box;filter:brightness(.5)'></div>"
                 "<div class=r style='left:300px;background:#ff8040;filter:invert(1)'></div>"
                 "<div style='left:350px;background:#ff8040;filter:blur(2px) brightness(.5)'></div>"
                 "<img src=quad.png style='left:0;top:50px;filter:brightness(.5)'>"
                 "<div style='left:50px;top:50px;width:20px;height:20px;border:10px solid transparent;"
                 "border-image-source:url(quad.png);border-image-slice:1;filter:invert(1)'></div>"
                 "<div style='left:100px;top:50px;background:#ff8040;filter:blur(2px) invert(1)'></div>"
                 "<div style='left:150px;top:50px;background:#ff8040;filter:blur(2px) grayscale(1)'></div>"
                 "<div style='left:200px;top:50px;width:1px;height:1px;"
                 "box-shadow:20px 20px 4px 15px #808080;filter:brightness(.5)'></div>");
    CHECK(p.near(20, 20, 64, 64, 64));
    CHECK(p.near(70, 20, 0, 127, 191));
    CHECK(p.near(120, 20, 255, 192, 160));
    CHECK(p.near(170, 20, 150, 150, 150));
    CHECK(p.near(220, 20, 64, 64, 64));
    CHECK(p.near(270, 20, 64, 64, 64));
    CHECK(p.near(320, 20, 0, 127, 191));
    CHECK(p.near(370, 20, 127, 64, 32));
    CHECK(p.near(38, 88, 128, 128, 128));   // the image's white corner
    CHECK(p.near(53, 53, 0, 255, 255));     // the border image's red corner
    CHECK(p.near(120, 70, 0, 127, 191));
    CHECK(p.near(170, 70, 150, 150, 150));
    CHECK(p.near(220, 70, 64, 64, 64));
}

// The colours of a colour glyph (an emoji) are filtered as well, and only for
// the text under the filter.
void test_color_filters_on_color_glyphs() {
    const weva_font_backend font = block_font();
    const Page p("<style>div{position:absolute;left:0;font:20px/20px x;color:#ff8040}</style>"
                 "<div style='top:0'>aE</div><div style='top:20px;filter:invert(1)'>aEaE</div>"
                 "<div style='top:40px;filter:grayscale(1)'>EaE</div>", 400, 300, &font);
    CHECK(p.near(10, 10, 255, 128, 64) && p.near(30, 10, 255, 128, 64));
    for (int x : {10, 30, 50, 70}) CHECK(p.near(x, 30, 0, 127, 191));
    for (int x : {10, 30, 50}) CHECK(p.near(x, 50, 150, 150, 150));
}

// Stop positions in any length unit, calc() of a length and a percentage, and
// calc() of angles.
void test_gradient_stop_units() {
    const Page p("<style>div{height:20px;width:400px;position:absolute;left:0}</style>"
                 "<div style='top:0;background:linear-gradient(to right,#f00,#00f 40px,#0f0 calc(100% - 40px),#000)'></div>"
                 "<div style='top:20px;background:linear-gradient(90deg,#f00 2rem,#00f 2rem)'></div>"
                 "<div style='top:40px;font-size:20px;background:linear-gradient(90deg,#f00 3em,#00f 3em)'></div>"
                 "<div style='top:60px;background:linear-gradient(90deg,#f00 25vw,#00f 0)'></div>"
                 "<div style='top:80px;width:100px;height:100px;"
                 "background:conic-gradient(#f00 calc(.35 * 360deg),#00f calc(.35 * 360deg))'></div>"
                 "<div style='top:80px;left:120px;width:100px;height:100px;"
                 "background:conic-gradient(#f00 calc(25% + 36deg),#00f 0)'></div>"
                 "<div style='top:80px;left:240px;width:100px;height:100px;"
                 "background:radial-gradient(circle 50px,#f00 calc(50% + 5px),#00f 0)'></div>"
                 "<div style='top:190px;background:linear-gradient(90deg,#f00 calc(50% + 2em),#00f 0)'></div>"
                 "<div style='top:210px;background:linear-gradient(calc(45deg + 45deg),#f00 50%,#00f 0)'></div>"
                 "<div style='top:230px;background:repeating-linear-gradient(90deg,#f00 0,#f00 1rem,#00f 1rem,#00f 2rem)'></div>"
                 "<div style='top:250px;background:linear-gradient(90deg,#f00,calc(100% - 40px),#00f)'></div>"
                 "<div style='top:270px;background:linear-gradient(90deg,#f00 min(50%,100px),#00f 0)'></div>");
    CHECK(p.near(41, 5, 0, 1, 254));
    CHECK(p.near(200, 5, 0, 128, 127));
    CHECK(p.near(358, 5, 0, 254, 1));
    CHECK(p.near(31, 25, 255, 0, 0) && p.near(33, 25, 0, 0, 255));
    CHECK(p.near(59, 45, 255, 0, 0) && p.near(61, 45, 0, 0, 255));
    CHECK(p.near(99, 65, 255, 0, 0) && p.near(101, 65, 0, 0, 255));
    CHECK(p.near(99, 160, 255, 0, 0) && p.near(50, 170, 0, 0, 255));
    CHECK(p.near(200, 100, 255, 0, 0) && p.near(150, 178, 0, 0, 255));
    CHECK(p.near(318, 130, 255, 0, 0) && p.near(322, 130, 0, 0, 255));
    CHECK(p.near(231, 195, 255, 0, 0) && p.near(233, 195, 0, 0, 255));
    CHECK(p.near(199, 215, 255, 0, 0) && p.near(201, 215, 0, 0, 255));
    CHECK(p.near(15, 235, 255, 0, 0) && p.near(17, 235, 0, 0, 255) && p.near(33, 235, 255, 0, 0));
    CHECK(p.near(200, 255, 252, 0, 3));
    CHECK(p.near(359, 255, 129, 0, 127));
    CHECK(p.near(99, 275, 255, 0, 0) && p.near(101, 275, 0, 0, 255));
}

// A blurred text shadow has the colour it was given: its texels are sRGB.
void test_blurred_text_shadow_color() {
    const Page p("<style>div{position:absolute;left:0;font:80px/100px Arial;color:transparent;width:300px}</style>"
                 "<div style='top:0;text-shadow:0 0 1px #808080'>H</div>"
                 "<div style='top:100px;text-shadow:0 0 1px #ff8800'>H</div>"
                 "<div style='top:200px;text-shadow:0 0 1px #808080;filter:brightness(.5)'>H</div>");
    // On a stem of the stub font's "H", well inside the blur's edge.
    CHECK(p.near(4, 20, 128, 128, 128));
    CHECK(p.near(4, 120, 255, 136, 0));
    CHECK(p.near(4, 220, 64, 64, 64));
}

// A column rule stands between two columns that both have content, including
// columns past the count, and nowhere else.
void test_column_rules_between_filled_columns() {
    const Page p("<style>div{position:absolute;left:0;font:16px/20px monospace;column-gap:20px;"
                 "column-rule:4px solid #f00}p{margin:0;break-before:column}</style>"
                 "<div style='top:0;width:400px;columns:4'>x</div>"
                 "<div style='top:50px;width:380px;columns:4'><p>1</p><p>2</p></div>"
                 "<div style='top:100px;width:200px;columns:2'><p>1</p><p>2</p><p>3</p></div>"
                 "<div style='top:150px;width:100px;columns:1'><p>1</p><p>2</p></div>");
    CHECK(p.near(95, 10, 255, 255, 255) && p.near(200, 10, 255, 255, 255));
    CHECK(p.near(90, 60, 255, 0, 0) && p.near(190, 60, 255, 255, 255));
    CHECK(p.near(100, 110, 255, 0, 0) && p.near(210, 110, 255, 0, 0));
    CHECK(p.near(110, 160, 255, 0, 0));
}

// A clip-path whose shape is empty clips everything, which is how a reveal
// starts; one that does not parse clips nothing.
void test_empty_clip_path_paints_nothing() {
    for (const char* shape : {"circle(0)", "inset(50%)", "inset(0 100% 0 0)", "inset(0 60%)", "ellipse(0 50%)",
                              "polygon(0 0,100% 0)", "polygon(0 0,100% 0,50% 0)", "inset(0 60% round 4px)",
                              "circle(calc(5px - 10px))"}) {
        const Page p("<div style='width:40px;height:40px;background:#f00;box-shadow:0 0 0 5px #00f;clip-path:" +
                     std::string(shape) + "'>x<p style='position:fixed;left:0;top:0;margin:0;width:20px;"
                     "height:20px;background:#0f0'></p></div>");
        CHECK(p.near(30, 30, 255, 255, 255));
        CHECK(p.near(10, 10, 255, 255, 255));
    }
    for (const char* shape : {"circle(-5px)", "garbage(1)", "polygon(foo)", "circle(foo)", "inset(foo)",
                              "polygon(a b,c d,e f)", "circle(farthest-side at 200% 50%)"}) {
        const Page p("<div style='width:40px;height:40px;background:#f00;clip-path:" + std::string(shape) + "'></div>");
        CHECK(p.near(30, 30, 255, 0, 0));
    }
    // Shown again when the shape opens, and gone again when it closes.
    Page p("<div id=a style='width:40px;height:40px;background:#f00;clip-path:circle(0)'></div>");
    const weva_element_t a = weva_document_query(p.doc, "#a");
    CHECK(p.near(20, 20, 255, 255, 255));
    weva_element_set_attribute(p.doc, a, "style", "width:40px;height:40px;background:#f00;clip-path:circle(50%)");
    p.render();
    CHECK(p.near(20, 20, 255, 0, 0));
    weva_element_set_attribute(p.doc, a, "style", "width:40px;height:40px;background:#f00;clip-path:circle(0)");
    p.render();
    CHECK(p.near(20, 20, 255, 255, 255));
}

// A background wider than 1024 pixels keeps the detail its images and its
// gradient steps have; one with none to keep stays small.
void test_wide_backgrounds_stay_sharp() {
    const Page p("<style>div,img{position:absolute;left:0;width:1280px;height:20px}</style>"
                 "<div style='top:0;background:linear-gradient(90deg,#0f0 72%,#222 0)'></div>"
                 "<div style='top:20px;background:linear-gradient(90deg,#0f0 641.25px,#222 50%)'></div>"
                 "<div style='top:80px;width:1600px;background:url(quad.png)'></div>"
                 "<div style='top:100px;width:1595px;border:1px solid transparent;border-left-width:4px;height:18px;"
                 "border-image-source:url(quad.png);border-image-slice:1'></div>",
                 1600, 130);
    CHECK(p.near(920, 10, 0, 255, 0) && p.near(923, 10, 34, 34, 34));
    CHECK(p.near(640, 30, 0, 255, 0) && p.near(641, 30, 34, 34, 34));
    CHECK(p.near(3, 100, 255, 0, 0) && p.near(4, 100, 255, 255, 255));
    CHECK(p.near(1598, 100, 255, 255, 255) && p.near(1599, 100, 0, 255, 0));
    for (int x : {0, 700, 1598}) {
        CHECK(p.near(x, 80, 255, 0, 0) && p.near(x + 1, 80, 0, 255, 0));
        CHECK(p.near(x, 81, 0, 0, 255) && p.near(x + 1, 81, 255, 255, 255));
    }
    const auto widest = [](const Page& page) {
        size_t count = 0;
        int side = 0;
        const weva_texture* textures = weva_document_textures(page.doc, &count);
        for (size_t i = 0; i < count; ++i) side = std::max(side, textures[i].width);
        return side;
    };
    CHECK(widest(p) == 1600);
    const auto gradient = [&](const std::string& stops) {
        return widest(Page("<div style='height:20px;background:" + stops + "'></div>", 1600, 20));
    };
    CHECK(gradient("linear-gradient(90deg,#0f0 10px,#222 90%)") == 512);
    CHECK(gradient("linear-gradient(90deg,#0f0,#222 30%,#00f 30%,#fff)") == 1024);
    CHECK(gradient("linear-gradient(90deg,#0f0 50%,#222,#00f 800px)") == 1024);
    CHECK(gradient("linear-gradient(90deg,#0f0 800px,#222 802px)") == 1024);
    CHECK(gradient("radial-gradient(circle at 0 50%,#0f0 900px,#222 901px)") == 1024);
    CHECK(gradient("linear-gradient(#0f0 9px,#222 11px)") == 512);   // the 20 pixels it runs along are all there
    const Page stretched("<img src=quad.png style='display:block;width:1600px;height:20px'>", 1600, 20);
    CHECK(widest(stretched) == 1024);
    const Page huge("<div style='width:9000px;height:9000px;background:url(quad.png)'></div>", 1600, 20);
    CHECK(widest(huge) > 2048 && widest(huge) <= 4096);
}

// A new font or shaper draws the blurred shadows anew as well, whatever face
// number it goes by.
void test_text_shadows_follow_the_font() {
    int half = 1;
    const weva_font_backend full_font = block_font(), half_font = block_font(&half);
    const std::string body = "<div style='font:20px/20px x;text-shadow:80px 0 2px #f00'>aa</div>";
    Page p(body, 180, 20, &full_font);
    CHECK(p.near(90, 10, 255, 0, 0) && p.near(110, 10, 255, 0, 0));
    weva_document_set_font_backend(p.doc, &half_font, 1);
    p.render();
    CHECK(p.pixels == Page(body, 180, 20, &half_font).pixels);
    // The shaper leaves a block's width between the two.
    weva_document_set_font_backend(p.doc, &full_font, 1);
    p.render();
    CHECK(weva_document_set_font_shaper(p.doc, [](void*, uint64_t, const char*, size_t, double px, weva_shaped_glyph* out,
                                                  size_t capacity) -> size_t {
        for (uint32_t i = 0; i < 2 && i < capacity; ++i) out[i] = {'a', i, 2 * px, 0, 0, 0};
        return 2;
    }) == WEVA_OK);
    p.render();
    CHECK(p.near(90, 10, 255, 0, 0) && p.near(110, 10, 255, 255, 255) && p.near(130, 10, 255, 0, 0));
}

// What a clip cuts away is neither seen nor clicked, turned boxes included.
void test_clips_agree_between_paint_and_hits() {
    const Page p("<style>section{position:absolute;width:100px;height:100px;background:#f00}"
                 "section p{margin:0;position:absolute;background:#00f}"
                 "#back{position:absolute;left:0;top:0;width:400px;height:300px;background:#0f0}</style><div id=back></div>"
                 "<section id=hex style='left:0;top:0;clip-path:polygon(25% 0,75% 0,100% 50%,75% 100%,25% 100%,0 50%)'></section>"
                 "<section id=none style='left:100px;top:0;clip-path:circle(0)'>"
                 "<p id=in style='position:fixed;left:110px;top:10px;width:20px;height:20px'></p></section>"
                 "<section id=half style='left:200px;top:0;clip-path:inset(0 50% 0 0)'>"
                 "<p id=out style='left:20px;top:0;width:150px;height:50px'></p></section>"
                 "<section id=bad style='left:300px;top:0;clip-path:circle(-5px)'></section>"
                 "<section id=turned style='left:20px;top:120px;transform:rotate(45deg);clip-path:ellipse(50% 20%)'></section>"
                 "<section id=box style='left:170px;top:130px;transform:rotate(45deg);overflow:hidden'>"
                 "<p id=big style='left:-50px;top:-50px;width:200px;height:200px'></p></section>"
                 "<section id=skew style='left:300px;top:200px;height:50px;width:60px;transform:skewX(45deg);overflow:hidden'>"
                 "<p id=wide style='left:-50px;top:-50px;width:200px;height:200px'></p></section>");
    const struct { int x, y; const char* id; } points[] = {
        {5, 5, "back"}, {50, 50, "hex"}, {10, 50, "hex"}, {95, 95, "back"}, {150, 50, "back"}, {115, 15, "back"},
        {225, 60, "half"}, {225, 20, "out"}, {260, 20, "back"}, {330, 10, "bad"}, {305, 5, "bad"}, {70, 170, "turned"},
        {40, 140, "turned"}, {95, 145, "back"}, {100, 200, "turned"}, {155, 115, "back"}, {220, 180, "big"},
        {180, 140, "back"}, {285, 245, "back"}, {170, 240, "back"}, {155, 180, "big"}, {285, 180, "big"},
        {300, 205, "wide"}, {330, 225, "wide"}, {350, 245, "wide"}, {370, 205, "back"}, {300, 245, "back"},
    };
    for (const auto& point : points) {
        const std::string id = point.id;
        const weva_element_t hit = weva_document_element_at(p.doc, point.x + 0.5, point.y + 0.5);
        if (hit != weva_document_query(p.doc, ("#" + id).c_str())) std::printf("     %d,%d should hit %s\n", point.x, point.y, point.id);
        CHECK(hit == weva_document_query(p.doc, ("#" + id).c_str()));
        const bool blue = id == "out" || id == "big" || id == "wide";
        CHECK(id == "back" ? p.near(point.x, point.y, 0, 255, 0) : p.near(point.x, point.y, blue ? 0 : 255, 0, blue ? 255 : 0));
    }
}

// `background-clip: text` shows the element's whole background, each part of
// it where it lies in the element's box, through all the text in it.
void test_background_clip_text_reaches_nested_text() {
    const weva_font_backend font = block_font();
    const Page p("<style>h1,h1 *{margin:0;font:20px/20px x}h1{width:400px;height:20px;position:absolute;left:0}"
                 ".g{background:linear-gradient(90deg,#f00,#00f);background-clip:text;color:transparent}</style>"
                 "<h1 class=g style='top:0'>aa<b>aa</b><i style='color:#0f0'>a</i></h1>"
                 "<h1 style='top:20px'><span class=g>aaaa<b>aa</b></span></h1>"
                 "<h1 class=g style='top:40px;color:#0f0'>a</h1>"
                 "<h1 class=g style='top:60px;color:rgba(0,255,0,.5)'>aa</h1>"
                 "<h1 class=g style='top:80px;background-image:none;background-color:#f80'>a</h1>"
                 "<h1 class=g style='top:100px;height:40px;background-image:linear-gradient(#f00,#00f)'>a<p>a</p></h1>"
                 "<h1 class=g style='top:140px;padding-left:40px;width:360px'>a</h1>",
                 400, 200, &font);
    CHECK(p.near(5, 10, 251, 0, 3) && p.near(30, 10, 235, 0, 19) && p.near(60, 10, 216, 0, 38));
    CHECK(p.near(70, 10, 210, 0, 45) && p.near(90, 10, 0, 255, 0));
    CHECK(p.near(9, 30, 234, 0, 21, 5) && p.near(55, 30, 137, 0, 117, 5) && p.near(109, 30, 22, 0, 232, 5));
    CHECK(p.near(5, 50, 0, 255, 0));
    CHECK(p.near(5, 70, 125, 128, 1, 3) && p.near(30, 70, 117, 128, 9, 3));
    CHECK(p.near(5, 90, 255, 136, 0));
    CHECK(p.near(5, 105, 220, 0, 35, 9) && p.near(5, 135, 29, 0, 227, 9));
    CHECK(p.near(42, 150, 228, 0, 27) && p.near(30, 150, 255, 255, 255));
}

// A line-through lies over the glyphs, the other rules under them.
void test_text_decoration_layers() {
    const weva_font_backend font = block_font();
    const Page p("<style>div,input{position:absolute;left:0;font:20px/20px x;color:#000;padding:0;border:0;"
                 "text-decoration-line:line-through;text-decoration-thickness:6px;text-decoration-color:#f00}</style>"
                 "<div style='top:0'>aa</div>"
                 "<div style='top:40px;text-decoration-line:overline'>aa</div>"
                 "<div style='top:80px;text-decoration-line:overline line-through'>aa</div>"
                 "<input value=aa style='top:120px;height:20px'>", 100, 160, &font);
    CHECK(p.near(10, 3, 0, 0, 0) && p.near(10, 15, 255, 0, 0));
    CHECK(p.near(10, 43, 0, 0, 0));
    CHECK(p.near(10, 83, 0, 0, 0) && p.near(10, 95, 255, 0, 0));
    CHECK(p.near(10, 123, 0, 0, 0) && p.near(10, 135, 255, 0, 0));
}

// A box just outside a clip still shows the shadow or outline that reaches
// in, whatever unit it is written in.
void test_decorations_reach_into_a_clip() {
    const Page p("<style>section{position:absolute;top:0;width:40px;height:50px;overflow:hidden}"
                 "section div{margin:60px 0 0;height:10px;font-size:20px}</style>"
                 "<section style='left:0'><div style='box-shadow:0 -1em #f00'></div></section>"
                 "<section style='left:50px'><div style='outline:2px solid #f00;outline-offset:15px'></div></section>"
                 "<section style='left:100px'><div style='box-shadow:0 calc(-1 * 20px) rgb(255 0 0)'></div></section>"
                 "<section style='left:150px'><div style='box-shadow:0 0 0 1rem #f00'></div></section>"
                 "<section style='left:200px'><div style='filter:drop-shadow(0 -1em #f00);background:#00f'></div></section>"
                 "<section style='left:250px'><div style='box-shadow:0 0 0 5vw #f00'></div></section>");
    CHECK(p.near(20, 45, 255, 0, 0));
    CHECK(p.near(70, 44, 255, 0, 0));
    CHECK(p.near(120, 45, 255, 0, 0));
    CHECK(p.near(170, 46, 255, 0, 0));
    CHECK(p.near(220, 45, 255, 0, 0));
    CHECK(p.near(270, 45, 255, 0, 0));
    CHECK(p.near(20, 35, 255, 255, 255));
}

// A position may give its offsets from the far sides, and a percentage inside
// calc() is of the space the tile leaves, as a plain one is.
void test_background_position_offsets() {
    const struct { const char* position; int left, top; } cases[] = {
        {"right 12px center", 168, 10},      {"right 10px bottom 5px", 170, 15}, {"bottom 5px left 30px", 30, 15},
        {"center right 12px", 168, 10},      {"right 10% top", 162, 0},          {"left 10px top 5px", 10, 5},
        {"calc(100% - 12px) 50%", 168, 10},  {"calc(50% + 4px) 0", 94, 0},
    };
    for (const auto& c : cases) {
        const Page p("<div style='width:200px;height:40px;background:linear-gradient(#f00,#f00) no-repeat;"
                     "background-size:20px 20px;background-position:" + std::string(c.position) + "'></div>", 200, 40);
        CHECK(p.near(c.left, c.top, 255, 0, 0) && p.near(c.left + 19, c.top + 19, 255, 0, 0));
        CHECK(p.near(c.left - 1, c.top + 5, 255, 255, 255) && p.near(c.left + 20, c.top + 5, 255, 255, 255));
    }
    const Page p("<div style='width:200px;height:40px;"
                 "background:radial-gradient(circle at right 30px top 10px,#f00 8px,#00f 8px)'></div>", 200, 40);
    CHECK(p.near(164, 10, 255, 0, 0) && p.near(176, 10, 255, 0, 0));
    CHECK(p.near(159, 10, 0, 0, 255) && p.near(180, 10, 0, 0, 255) && p.near(170, 20, 0, 0, 255));

    // clip-path and object-position read positions the same way.
    const Page q("<style>div,img{position:absolute;left:0;width:100px;height:40px;background:#f00}"
                 "img{object-fit:none;background:none}</style>"
                 "<div style='top:0;clip-path:circle(10px at top right)'></div>"
                 "<div style='top:40px;clip-path:circle(5px at right 10px top 10px)'></div>"
                 "<div style='top:80px;clip-path:ellipse(10px 5px at bottom)'></div>"
                 "<div style='top:120px;clip-path:circle(5px at 20px)'></div>"
                 "<img src=quad.png style='top:160px;object-position:right 10px bottom 5px'>"
                 "<img src=quad.png style='top:200px;object-position:top right'>"
                 "<img src=quad.png style='top:240px;object-position:bottom'>");
    CHECK(q.near(97, 3, 255, 0, 0) && q.near(3, 3, 255, 255, 255));
    CHECK(q.near(90, 50, 255, 0, 0) && q.near(80, 50, 255, 255, 255));
    CHECK(q.near(50, 118, 255, 0, 0) && q.near(50, 100, 255, 255, 255));
    CHECK(q.near(20, 140, 255, 0, 0) && q.near(20, 130, 255, 255, 255));
    CHECK(q.near(88, 193, 255, 0, 0) && q.near(89, 193, 0, 255, 0) && q.near(88, 194, 0, 0, 255));
    CHECK(q.near(98, 200, 255, 0, 0) && q.near(98, 201, 0, 0, 255));
    CHECK(q.near(49, 278, 255, 0, 0) && q.near(49, 279, 0, 0, 255));
}

// Numbers, angles, integers and times written as calc() or a percentage. Each
// of these once had a reader of its own that knew only plain numbers, so
// scale(50%) drew fifty times the size and calc() was ignored.
void test_numbers_written_as_functions() {
    const Page p(
        "<style>div{position:absolute;background:#000}section{position:absolute;top:0;width:60px;height:60px}"
        "@keyframes w{from{width:0}to{width:40px}}</style>"
        "<div style='left:0;top:0;width:20px;height:20px;opacity:calc(.5 * .5)'></div>"
        "<div style='left:70px;top:20px;width:10px;height:10px;transform:scale(calc(1 + 1))'></div>"
        "<div style='left:110px;top:20px;width:40px;height:10px;transform:rotate(calc(2 * 45deg))'></div>"
        "<div style='left:170px;top:20px;width:10px;height:10px;transform:scale(200%)'></div>"
        "<div style='left:200px;top:0;width:20px;height:20px;background:#f00;z-index:calc(1 + 1)'></div>"
        "<div style='left:200px;top:0;width:20px;height:20px;background:#00f;z-index:1'></div>"
        "<section style='left:250px;display:flex'><i style='flex-grow:calc(1 + 1);background:#f00'></i><i style='flex-grow:1;background:#00f'></i></section>"
        "<section style='left:320px;display:flex'><i style='flex:1;background:#f00'></i><i style='flex:1;background:#00f;order:calc(0 - 1)'></i></section>"
        "<div style='left:10px;top:90px;width:40px;height:10px;transform:rotate(0.25TURN)'></div>"
        "<div style='left:70px;top:80px;width:20px;height:20px;background:#f00;filter:grayscale()'></div>"
        "<div style='left:110px;top:80px;width:20px;height:20px;background:#fff;filter:invert(calc(50% + 50%))'></div>"
        "<div style='left:140px;top:80px;width:20px;height:20px;background:#f00;z-index:9999999999'></div>"
        "<div style='left:140px;top:80px;width:20px;height:20px;background:#00f;z-index:5'></div>"
        "<div style='left:200px;top:80px;width:0;height:20px;animation:w 1s linear both;animation-delay:calc(-1 * (300ms + .2s));animation-iteration-count:calc(2);animation-play-state:paused'></div>"
        "<div style='left:260px;top:90px;width:40px;height:10px;rotate:0 0 1 90deg'></div>"
        "<div style='left:330px;top:90px;width:10px;height:10px;scale:calc(50% + 150%)'></div>");
    const struct { int x, y, r, g, b; } chrome[] = {
        {5, 5, 191, 191, 191}, {66, 16, 0, 0, 0}, {130, 10, 0, 0, 0}, {114, 25, 255, 255, 255}, {166, 16, 0, 0,
        0}, {205, 5, 255, 0, 0}, {285, 30, 255, 0, 0}, {295, 30, 0, 0, 255}, {325, 30, 0, 0, 255}, {375, 30,
        255, 0, 0}, {30, 75, 0, 0, 0}, {12, 95, 255, 255, 255}, {75, 85, 54, 54, 54}, {115, 85, 0, 0, 0}, {145,
        85, 255, 0, 0}, {215, 85, 0, 0, 0}, {225, 85, 255, 255, 255}, {280, 75, 0, 0, 0}, {264, 95, 255, 255,
        255}, {326, 86, 0, 0, 0}};
    for (const auto& c : chrome) {
        const bool same = p.near(c.x, c.y, c.r, c.g, c.b);
        if (!same) std::printf("at %d,%d\n", c.x, c.y);
        CHECK(same);
    }
}

// drop-shadow() takes its colour first or last, and without one the text
// colour; its lengths, and a blur's, may be calc().
void test_filter_arguments() {
    const Page p(
        "<style>div{position:absolute;width:20px;height:20px;background:#00f;color:#0f0}</style>"
        "<div style='left:20px;top:20px;filter:drop-shadow(red 30px 0)'></div>"
        "<div style='left:100px;top:20px;filter:drop-shadow(30px 0)'></div>"
        "<div style='left:180px;top:20px;filter:drop-shadow(calc(10px + 1em) 0 0 rgb(255 0 0))'></div>"
        "<div style='left:20px;top:80px;filter:blur(calc(2px * 2))'></div>"
        "<style>div.a{background:none;filter:drop-shadow(red 30px 0)}p{margin:0;width:20px;height:20px}</style>"
        "<div class=a style='left:100px;top:80px'><b>i</b></div>"
        "<div class=a style='left:180px;top:80px'><p style='background:#00f'></p></div>");
    CHECK(p.near(60, 30, 255, 0, 0) && p.near(140, 30, 0, 255, 0) && p.near(216, 30, 255, 0, 0));
    CHECK(p.near(145, 95, 255, 255, 255));   // no rectangle around an icon that is a letter
    CHECK(p.near(220, 90, 255, 0, 0));
    CHECK(p.near(18, 90, 166, 166, 255, 12));
}

// An underline goes through everything in the flow of the element that asks
// for it, in that element's colour and place, and stops at what is out of it.
// Where the lines run is Chrome's.
void test_decorations_reach_descendants() {
    const std::string style = "<style>body{font:20px/30px sans-serif}p,div{margin:0;color:#f00}p{height:30px}i{font-style:normal;color:#00f}"
                              ".u{text-decoration:underline 4px}</style>";
    struct Case { const char* html; const char* id; std::array<int, 3> color; bool lined; };
    const Case cases[] = {
        {"<p class=u>MM<i id=x>MM</i></p>", "#x", {255, 0, 0}, true},
        {"<p class=u>MM<i id=x style='text-decoration:none'>MM</i></p>", "#x", {255, 0, 0}, true},
        {"<p class=u>MM<i><i><i id=x>MM</i></i></i></p>", "#x", {255, 0, 0}, true},
        {"<p>MM<u style='text-decoration-thickness:4px'><i id=x>MM</i></u></p>", "#x", {255, 0, 0}, true},
        {"<div class=u style='color:#0a0'><p id=x style='width:20px'>MM</p></div>", "#x", {0, 170, 0}, true},
        {"<div class=u style='color:#0a0;display:flex'><i id=x>MM</i></div>", "#x", {0, 170, 0}, true},
        {"<p class=u>MM<i id=x style='font-size:10px'>MMMM</i></p>", "#x", {255, 0, 0}, true},
        {"<p class=u>MM <i id=x>MM</i></p>", "#x", {255, 0, 0}, true},
        {"<p class=u style='visibility:hidden'>MM<i id=x style='visibility:visible'>MM</i></p>", "#x", {255, 0, 0}, true},
        {"<p class=u>MM<i id=x style='display:inline-block'>MM</i></p>", "#x", {255, 0, 0}, false},
        {"<p class=u><i id=x style='float:left'>MM</i>MM</p>", "#x", {255, 0, 0}, false},
        {"<p class=u style='position:relative'>MM<i id=x style='position:absolute;left:60px;top:0'>MM</i></p>", "#x", {255, 0, 0}, false},
    };
    const auto lined = [](const Page& p, const char* id, const std::array<int, 3>& color) {
        double x = 0, y = 0, w = 0, h = 0;
        CHECK(weva_element_bounds(p.doc, weva_document_query(p.doc, id), &x, &y, &w, &h) == WEVA_OK && w > 8);
        int rows = 0;
        for (int row = 15; row < 30; ++row) {
            bool all = true;
            for (double at = x + 1; at < x + w - 1; ++at) {
                const uint8_t* px = &p.pixels[(static_cast<size_t>(row) * p.width + static_cast<size_t>(at)) * 4];
                for (int c = 0; c < 3; ++c) all = all && std::abs(px[c] - color[c]) < 3;
            }
            rows += all;
        }
        return rows >= 3 && rows <= 5;
    };
    for (const Case& c : cases) {
        const Page p(style + c.html);
        const bool same = lined(p, c.id, c.color) == c.lined;
        CHECK(same);
        if (!same) std::printf("     %s\n", c.html);
    }

    // Both reach blocks that are painted from what was kept of the last update.
    for (const char* rule : {"text-decoration:underline 4px #0a0", "background:linear-gradient(#0a0,#0a0) text;color:#0000"}) {
        const std::string css = style + "<style>p{color:inherit}.u{text-decoration:none}.on{" + rule + "}</style>";
        for (const char* first : {"", "u"}) {
            Page live(css + "<div class='" + first + "' id=d><section><p id=x>MM</p><p>MM</p></section></div>");
            weva_element_set_attribute(live.doc, weva_document_query(live.doc, "#d"), "class", "on");
            live.render();
            CHECK(live.pixels == Page(css + "<div class=on id=d><section><p id=x>MM</p><p>MM</p></section></div>").pixels);
            weva_element_set_style(live.doc, weva_document_query(live.doc, "#d"), "text-decoration-color", "red");
            weva_element_set_style(live.doc, weva_document_query(live.doc, "#d"), "background-image", "linear-gradient(red,red)");
            live.render();
            CHECK(live.pixels == Page(css + "<div class=on id=d style='text-decoration-color:red;background-image:linear-gradient(red,red)'>"
                                            "<section><p id=x>MM</p><p>MM</p></section></div>").pixels);
        }
    }
}

// A group is a surface the size of the page to a host, so the ones that would
// look the same without it are published as plain draws.
// Chrome 152's pixels for the same page.
void test_border_image_shorthand() {
    const Page p("<style>div{position:absolute;top:20px;box-sizing:border-box;width:60px;height:60px;border:10px solid #f0f}</style>"
                 "<div style='left:20px;border-image:linear-gradient(90deg,#f00,#00f) 1'></div>"
                 "<div style='left:120px;border-image:linear-gradient(#0a0,#0a0) 1 / 1 / 6px'></div>"
                 "<div style='left:220px;border-image:linear-gradient(#0a0,#0a0) 1;border:10px solid #0ff'></div>"
                 "<div style='left:320px;border-image:linear-gradient(#0a0,#0a0) 20 fill'></div>"
                 "<div style='left:20px;top:120px;border-image:url(quad.png) 1'></div>"
                 "<div style='left:120px;top:120px;border-width:4px;border-image:url(quad.png) 1 / 12px'></div>");
    CHECK(p.near(22, 50, 251, 0, 4, 8) && p.near(77, 50, 4, 0, 251, 8) && p.near(50, 50, 255, 255, 255));
    CHECK(p.near(116, 50, 0, 170, 0) && p.near(110, 50, 255, 255, 255) && p.near(130, 50, 255, 255, 255));
    CHECK(p.near(222, 50, 0, 255, 255));
    CHECK(p.near(350, 50, 0, 170, 0));
    CHECK(p.near(25, 125, 255, 0, 0) && p.near(50, 150, 255, 255, 255));
    CHECK(p.near(130, 130, 255, 0, 0));   // wider than the border itself
}

void test_opacity_groups_only_where_shapes_overlap() {
    struct Count { size_t groups = 0, draws = 0; float opacity = 0; };
    const auto count = [](const Page& page) {
        Count c;
        const weva_draw* draws = weva_document_draws(page.doc, &c.draws);
        for (size_t i = 0; i < c.draws; ++i) {
            if (draws[i].kind != WEVA_DRAW_BEGIN_OPACITY_GROUP) continue;
            ++c.groups;
            c.opacity = draws[i].group_opacity;
        }
        return c;
    };
    const auto style = [](Page& page, const char* id, const char* text) {
        const weva_element_t element = weva_document_query(page.doc, id);
        weva_element_set_attribute(page.doc, element, "style", text);
        page.render();
    };
    const std::string css = "<style>div{position:absolute;width:40px;height:40px}</style>";
    {
        std::string body = css;
        for (int i = 0; i < 40; ++i)
            body += "<div style='background:#000;opacity:.5;left:" + std::to_string(i % 8 * 50) + "px;top:" +
                    std::to_string(i / 8 * 50) + "px'></div>";
        Page page(body);
        CHECK(count(page).groups == 0);
        CHECK(page.near(20, 20, 128, 128, 128));
        CHECK(page.near(45, 20, 255, 255, 255));
        CHECK(page.near(370, 220, 128, 128, 128));
    }
    {   // Children apart, then one over the other, then apart again: the one
        // that did not change has to get its own colour back each time.
        Page page(css + "<div id=p style='opacity:.5;width:200px'><div id=a style='background:#000;left:0'></div>"
                        "<div id=b style='background:#f00;left:60px'></div></div>");
        CHECK(count(page).groups == 0);
        CHECK(page.near(20, 20, 128, 128, 128));
        CHECK(page.near(80, 20, 255, 128, 128));
        style(page, "#b", "background:#f00;left:20px");
        CHECK(count(page).groups == 1);
        CHECK(page.near(10, 20, 128, 128, 128));
        CHECK(page.near(30, 20, 255, 128, 128));
        style(page, "#b", "background:#f00;left:60px");
        CHECK(count(page).groups == 0);
        CHECK(page.near(20, 20, 128, 128, 128));
        style(page, "#p", "opacity:.25;width:200px");
        CHECK(count(page).groups == 0);
        CHECK(page.near(20, 20, 191, 191, 191));
        style(page, "#p", "width:200px");
        CHECK(count(page).groups == 0);
        CHECK(page.near(20, 20, 0, 0, 0));
    }
    {   // One inside the other: the inner fades by both.
        Page page(css + "<div style='opacity:.5'><div style='opacity:.5;background:#000'></div></div>");
        CHECK(count(page).groups == 0);
        CHECK(page.near(20, 20, 191, 191, 191));
    }
    {   // The inner folds into the outer, whose own background it covers.
        Page page(css + "<div style='opacity:.5;background:#fff'><div style='opacity:.5;background:#000'></div></div>");
        CHECK(count(page).groups == 1);
        CHECK(count(page).opacity == .5f);
        CHECK(page.near(20, 20, 191, 191, 191));
    }
    {   // A glow ends where its box begins. The pixels are Chrome's.
        const Page page("<style>div{position:absolute;top:30px;width:40px;height:40px;opacity:.5}</style>"
                        "<div style='left:30px;background:#00f;border-radius:50%;box-shadow:0 0 12px 6px #f00'></div>"
                        "<div style='left:130px;background:linear-gradient(#0a0,#0a0);border-radius:50%;box-shadow:0 0 12px 6px #f00'></div>"
                        "<div style='left:230px;background:#00f8;box-shadow:10px 10px #f00'></div>", 320, 100);
        CHECK(count(page).groups == 0);
        CHECK(page.near(50, 50, 128, 128, 255) && page.near(50, 30, 128, 128, 255, 6) && page.near(50, 25, 255, 188, 188, 6));
        CHECK(page.near(150, 50, 128, 213, 128) && page.near(150, 74, 255, 188, 188, 6));
        CHECK(page.near(250, 50, 187, 187, 255) && page.near(276, 50, 255, 128, 128) && page.near(250, 76, 255, 128, 128));
    }
    for (const char* over : {"border:4px solid red", "outline:4px solid red;outline-offset:-10px", "box-shadow:0 0 9px red,0 0 9px blue",
                             "box-shadow:inset 0 0 9px red"}) {
        const Page page(css + "<div style='opacity:.5;background:#000;" + over + "'></div>");
        CHECK(count(page).groups == 1);
    }
    CHECK(count(Page("<input type=checkbox checked style='opacity:.5;background:#fff'>")).groups == 1);
    {   // What reads or mixes with the surface below keeps its group.
        Page page(css + "<div style='opacity:.5;left:0'><div style='background:#000;mix-blend-mode:multiply'></div></div>"
                        "<div style='opacity:.5;backdrop-filter:blur(2px);left:100px'></div>");
        CHECK(count(page).groups == 2);
    }
}

// An element that fades and blends still mixes with the page: its opacity is
// that of the result, not a surface of its own to blend in.
void test_opacity_and_blend_mode_on_one_element() {
    const Page p("<style>div{position:absolute;width:40px;height:40px;top:0}</style>"
                 "<div style='left:0;background:#0f0'></div><div style='left:0;background:#00f;mix-blend-mode:multiply;opacity:.5'></div>"
                 "<div style='left:60px;background:#0f0'></div><div style='left:60px;background:#f00;mix-blend-mode:screen;opacity:.5'></div>"
                 "<div style='left:120px;background:#8080ff'></div><div style='left:120px;background:#ff8080;mix-blend-mode:difference;opacity:.25'></div>"
                 "<div style='left:180px;background:#0f0'></div><div style='left:180px;mix-blend-mode:multiply;opacity:.5'>"
                 "<div style='background:#00f;width:20px'></div><div style='background:#f00;left:20px;width:20px'></div></div>"
                 "<div style='left:240px;background:#0f0'></div><div style='left:240px;mix-blend-mode:multiply'><div style='background:#00f;opacity:.5'></div></div>");
    CHECK(p.near(20, 20, 0, 127, 0));
    CHECK(p.near(80, 20, 127, 255, 0));
    CHECK(p.near(140, 20, 128, 96, 223));
    CHECK(p.near(190, 20, 0, 127, 0) && p.near(210, 20, 0, 127, 0));
    CHECK(p.near(260, 20, 0, 127, 0));
}

// The modes that take the whole colour, between background layers and between
// elements. The colours are Chrome's.
void test_blend_modes_of_whole_colours() {
    const struct { const char* mode; int r, g, b; bool layers; } chrome[] = {
        {"hue", 160, 56, 16, true}, {"saturation", 40, 79, 216, true}, {"color", 178, 50, 2, true},
        {"luminosity", 94, 126, 238, true}, {"soft-light", 95, 66, 162, true}, {"color-burn", 19, 0, 0, true},
        {"hue", 160, 56, 16, false}, {"saturation", 40, 79, 216, false}, {"color", 178, 50, 2, false},
        {"luminosity", 94, 126, 238, false}, {"color-dodge", 255, 128, 237, false}};
    std::string html = "<style>div{position:absolute;width:20px;height:40px;top:0}.l{background:linear-gradient(#e06030,#e06030),#3050c0}"
                       ".a{background:#3050c0}.b{background:#e06030}</style>";
    int x = 0;
    for (const auto& c : chrome) {
        const std::string left = "left:" + std::to_string(x) + "px", mode = std::string("blend-mode:") + c.mode;
        html += c.layers ? "<div class=l style='" + left + ";background-" + mode + "'></div>"
                         : "<div class=a style='" + left + "'></div><div class=b style='" + left + ";mix-" + mode + "'></div>";
        x += 20;
    }
    const Page p(html);
    x = 10;
    for (const auto& c : chrome) {
        CHECK(p.near(x, 20, c.r, c.g, c.b));
        x += 20;
    }
}

// CSS 2.1 Appendix E across ordinary wrappers: a positioned box belongs to the
// stacking context, not to its parent. What is painted on top is also hit.
void test_layers_leave_their_parents() {
    Page p("<style>section{position:absolute;width:60px;height:60px;z-index:0}"
                 "i{display:block;width:40px;height:40px;background:#00f}"
                 "b{display:block;position:absolute;left:0;top:0;width:40px;height:40px;background:#f00}</style>"
                 "<section style='left:0;top:0'><div><b id=b0 style='z-index:10'></b></div><i id=i0 style='position:relative'></i></section>"
                 "<section style='left:60px;top:0'><div><b id=b1></b></div><i id=i1></i></section>"
                 "<section style='left:120px;top:0'><div><b id=b2 style='z-index:1'></b></div><i id=i2 style='position:relative;z-index:2'></i></section>"
                 "<section style='left:180px;top:0'><div><p style='margin:0'><b id=b3 style='z-index:3'></b></p></div><i id=i3 style='position:relative;z-index:2'></i></section>"
                 "<section style='left:240px;top:0'><div style='position:relative;z-index:1'><b id=b4 style='z-index:100'></b></div><i id=i4 style='position:relative;z-index:2'></i></section>"
                 "<section style='left:0;top:60px'><i id=i5><b id=b5 style='z-index:-1'></b></i></section>"
                 "<section style='left:60px;top:60px'><i id=i6 style='isolation:isolate'><b id=b6 style='z-index:-1'></b></i></section>"
                 "<section style='left:120px;top:60px'><i id=i7 style='isolation:isolate;background:#f00'></i><i id=i7b style='margin-top:-40px'></i></section>"
                 "<section style='left:180px;top:60px'><i id=i8 style='background:#f00;transform:translate(0,40px)'></i><i id=i8b></i></section>"
                 "<section style='left:240px;top:60px'><div style='display:flex'><i id=i9 style='z-index:1;background:#f00'></i></div><i id=i9b style='position:relative;margin-top:-40px'></i></section>"
                 "<section style='left:0;top:120px'><div style='overflow:hidden;position:relative;height:20px'><b id=b10 style='z-index:9'></b></div><i id=i10 style='position:relative;margin-top:-20px'></i></section>"
                 "<section style='left:60px;top:120px'><div><b id=b11 style='position:fixed;left:60px;top:120px'></b></div><i id=i11></i></section>"
                 "<section style='left:120px;top:120px'><div><b id=b12 style='z-index:99999999999'></b></div><i id=i12 style='position:relative;z-index:5'></i></section>"
                 "<section style='left:180px;top:120px'><div style='position:relative'><b id=b13></b><b id=b13b style='z-index:2;background:#0f0'></b></div><i id=i13 style='position:relative;z-index:1'></i></section>"
                 "<section style='left:240px;top:120px'><div style='clip-path:inset(0)'><b id=b14></b></div></section>", 320, 200);
    const struct { int x, y; const char* id; int r, g, b; } points[] = {
        {10, 10, "b0", 255, 0, 0},     // the menu over the next block
        {70, 10, "b1", 255, 0, 0},     // without a z-index as well
        {130, 10, "i2", 0, 0, 255},    // z-index 1 under 2, in different parents
        {190, 10, "b3", 255, 0, 0},    // and 3 over 2
        {250, 10, "i4", 0, 0, 255},    // 100 stays in its context of 1
        {10, 70, "i5", 0, 0, 255},     // -1 goes under its parent
        {70, 70, "b6", 255, 0, 0},     // unless that is the context
        {130, 70, "i7", 255, 0, 0},    // a context that is not positioned
        {190, 110, "i8", 255, 0, 0},   // the same by its transform
        {250, 70, "i9", 255, 0, 0},    // a flex item
        {10, 130, "b10", 255, 0, 0},   // cut by a wrapper it is lifted out of
        {10, 150, "i10", 0, 0, 255},
        {70, 130, "b11", 255, 0, 0},   // fixed
        {130, 130, "b12", 255, 0, 0},  // a z-index past the range of int
        {190, 130, "b13b", 0, 255, 0},
        {250, 130, "", 255, 255, 255}, // clip-path on a box without a height
    };
    for (const auto& at : points) {
        CHECK(p.near(at.x, at.y, at.r, at.g, at.b));
        CHECK(p.hit(at.x, at.y) == at.id);
    }
    // `order` counts as the place in the document (Flexbox 5.4), for what is
    // lifted out of the items as well. Out of flow it counts as 0.
    const Page flex("<style>section{display:flex;width:80px;height:40px;position:absolute;top:0}i{width:40px;height:40px}"
                    "b{position:absolute;left:0;top:0;width:40px;height:40px}.r{background:#f00}.b{background:#00f}</style>"
                    "<section style='left:0'><i style='order:1'><b id=a1 class=r></b></i><i><b class=b></b></i></section>"
                    "<section style='left:100px'><i style='order:1'><b id=b1 class=r style='z-index:1'></b></i><i><b class=b style='z-index:1'></b></i></section>"
                    "<section style='left:200px'><i style='order:1;margin-left:-40px'><b id=c1 class=r></b></i><i class=b></i></section>"
                    "<section style='left:300px'><i id=d1 class=r style='order:1'></i><i class=b style='margin-right:-40px'></i></section>"
                    "<section style='left:400px'><b class=b style='order:1'></b><b id=e1 class=r></b></section>", 500, 60);
    const char* const above[] = {"a1", "b1", "c1", "d1", "e1"};
    for (int i = 0; i < 5; ++i) {
        CHECK(flex.near(100 * i + 20, 20, 255, 0, 0));
        CHECK(flex.hit(100 * i + 20, 20) == above[i]);
    }
    // The order follows changes that move nothing.
    const auto restyle = [&p](const char* id, const char* style) {
        weva_element_set_attribute(p.doc, weva_document_query(p.doc, id), "style", style);
    };
    restyle("#i9", "background:#f00");                                // no longer lifted
    restyle("#i7b", "margin-top:-40px;opacity:.999");                 // lifted now, and later
    restyle("#b2", "z-index:3");
    p.render();
    CHECK(p.near(250, 70, 0, 0, 255) && p.hit(250, 70) == "i9b");
    CHECK(p.near(130, 70, 0, 0, 255) && p.hit(130, 70) == "i7b");
    CHECK(p.near(130, 10, 255, 0, 0) && p.hit(130, 10) == "b2");
}

// Random pages, changed step by step, against Appendix E written out over the
// markup: sort every stacking context, then see which box is on top.
void test_layers_match_appendix_e() {
    unsigned seed = 11;
    const auto random = [&seed](unsigned n) { return (seed = seed * 1103515245u + 12345u) / 65536u % n; };
    struct Node {
        std::vector<int> children;
        int parent = -1;
        std::string position, z;
        bool isolates = false, clips = false;
        int left = 0, top = 0, width = 0, height = 0;
        weva_element_t element = 0;
        double x = 0, y = 0, w = 0, h = 0;
        bool positioned() const { return position != "static"; }
        bool context() const { return isolates || (positioned() && z != "auto"); }
        bool layer() const { return positioned() || isolates; }
        int level() const { return positioned() && z != "auto" ? std::atoi(z.c_str()) : 0; }
    };
    int lifted = 0;
    for (int round = 0; round < 60; ++round) {
        std::vector<Node> nodes(1);
        nodes[0].isolates = true;
        const auto restyle = [&](Node& n) {
            const char* positions[] = {"static", "static", "static", "relative", "relative", "absolute"};
            const char* levels[] = {"auto", "auto", "auto", "0", "1", "2", "3", "-1"};
            n.position = positions[random(6)];
            n.z = levels[random(8)];
            n.isolates = random(8) == 0;
            n.clips = random(6) == 0;
            n.left = static_cast<int>(random(40)) - 10;
            n.top = static_cast<int>(random(40)) - 10;
            n.width = 20 + static_cast<int>(random(60));
            n.height = 10 + static_cast<int>(random(50));
        };
        const auto grow = [&](const auto& self, int parent, int depth) -> void {
            for (unsigned n = depth ? random(4) : 3; n > 0; --n) {
                const int id = static_cast<int>(nodes.size());
                nodes.emplace_back();
                nodes[id].parent = parent;
                nodes[parent].children.push_back(id);
                restyle(nodes[id]);
                if (depth < 4) self(self, id, depth + 1);
            }
        };
        grow(grow, 0, 0);
        const auto style = [&](int i) {
            const Node& n = nodes[i];
            return "position:" + n.position + ";z-index:" + n.z + ";left:" + std::to_string(n.left) + "px;top:" +
                   std::to_string(n.top) + "px;width:" + std::to_string(n.width) + "px;height:" +
                   std::to_string(n.height) + "px;background:rgb(" + std::to_string(i % 16 * 16) + "," +
                   std::to_string(i / 16 * 16) + ",0)" + (n.isolates ? ";isolation:isolate" : "") +
                   (n.clips ? ";overflow:hidden" : "");
        };
        const auto markup = [&](const auto& self, int i) -> std::string {
            std::string out;
            for (const int c : nodes[i].children)
                out += "<div id=n" + std::to_string(c) + " style='" + style(c) + "'>" + self(self, c) + "</div>";
            return out;
        };
        // The body would lie over negative layers, being in the flow.
        Page p("<div style='position:absolute;z-index:0;width:160px;height:120px'>" + markup(markup, 0) + "</div>", 160, 120);
        for (size_t i = 1; i < nodes.size(); ++i)
            nodes[i].element = weva_document_query(p.doc, ("#n" + std::to_string(i)).c_str());

        for (int step = 0; step < 6; ++step) {
            if (step) {
                const int i = 1 + static_cast<int>(random(static_cast<unsigned>(nodes.size()) - 1));
                const Node before = nodes[i];
                restyle(nodes[i]);
                // Half of the time only what no layout depends on.
                if (random(2)) {
                    const bool isolates = nodes[i].isolates;
                    nodes[i] = before;
                    nodes[i].isolates = isolates;
                }
                const std::string now = style(i);
                weva_element_set_attribute(p.doc, nodes[i].element, "style", now.c_str());
                p.render();
            }
            for (size_t i = 1; i < nodes.size(); ++i)
                weva_element_bounds(p.doc, nodes[i].element, &nodes[i].x, &nodes[i].y, &nodes[i].w, &nodes[i].h);
            std::vector<int> order;
            const auto flow = [&](const auto& self, int i) -> void {
                if (i) order.push_back(i);
                for (const int c : nodes[i].children) if (!nodes[c].layer()) self(self, c);
            };
            const auto paint = [&](const auto& self, int context) -> void {
                std::vector<int> layers;
                const auto collect = [&](const auto& again, int i) -> void {
                    for (const int c : nodes[i].children) {
                        if (nodes[c].layer()) layers.push_back(c);
                        if (!nodes[c].context()) again(again, c);
                        lifted += nodes[c].layer() && i != context;
                    }
                };
                collect(collect, context);
                std::stable_sort(layers.begin(), layers.end(),
                                 [&](int a, int b) { return nodes[a].level() < nodes[b].level(); });
                const auto each = [&](bool behind) {
                    for (const int l : layers) {
                        if ((nodes[l].level() < 0) != behind) continue;
                        if (nodes[l].context()) self(self, l);
                        else flow(flow, l);
                    }
                };
                if (context) order.push_back(context);
                each(true);
                for (const int c : nodes[context].children) if (!nodes[c].layer()) flow(flow, c);
                each(false);
            };
            paint(paint, 0);
            const auto inside = [&](int i, double x, double y) {
                const Node& n = nodes[i];
                return x >= n.x && x < n.x + n.w && y >= n.y && y < n.y + n.h;
            };
            const auto shown = [&](int i, double x, double y) {
                if (!inside(i, x, y)) return false;
                // A clip between an absolute box and its containing block
                // does not cut it.
                bool escaping = nodes[i].position == "absolute";
                for (int a = nodes[i].parent; a > 0; a = nodes[a].parent) {
                    if (nodes[a].positioned()) escaping = false;
                    if (!escaping && nodes[a].clips && !inside(a, x, y)) return false;
                    if (nodes[a].position == "absolute") escaping = true;
                }
                return true;
            };
            int wrong = 0;
            for (int y = 3; y < 120; y += 7)
                for (int x = 3; x < 160; x += 7) {
                    int top = 0;
                    for (const int i : order) if (shown(i, x + 0.5, y + 0.5)) top = i;
                    const int r = top ? top % 16 * 16 : 255, g = top ? top / 16 * 16 : 255, b = top ? 0 : 255;
                    wrong += !p.near(x, y, r, g, b);
                    wrong += p.hit(x + 0.5, y + 0.5) != (top ? "n" + std::to_string(top) : "");
                }
            CHECK(wrong == 0);
            if (wrong) {
                std::printf("     round %d step %d: %s\n", round, step, markup(markup, 0).c_str());
                return;
            }
        }
    }
    CHECK(lifted > 500);
}
