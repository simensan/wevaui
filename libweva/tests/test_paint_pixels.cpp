#include "check.h"
#include "weva/software_renderer.h"
#include "weva_c.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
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

    explicit Page(const std::string& body, int w = 400, int h = 300) : width(w), height(h) {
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
            r.render_mesh(std::move(v), std::vector<uint32_t>(d.indices, d.indices + d.index_count), {0, 0},
                          d.texture_id ? ids[d.texture_id] : TextureHandle{});
        }
        pixels = r.to_srgb_rgba();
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
