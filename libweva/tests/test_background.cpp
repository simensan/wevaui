// CSS Backgrounds L3 / Images L3: the background shorthand, gradient parsing
// and sampling, layer rasterization, and the painted result (one textured
// draw per gradient box; the body's background on the canvas).
#include "check.h"
#include "weva_c.h"
#include <algorithm>
#include <array>
#include "weva/background.h"
#include "weva/border_image.h"
#include "weva/image_store.h"
#include "weva/block_layout.h"
#include "weva/box_builder.h"
#include "weva/cascade.h"
#include "weva/dom.h"
#include "weva/font_metrics.h"
#include "weva/html.h"
#include "weva/paint.h"
#include "weva/positioning.h"
#include "weva/shorthand.h"
#include "weva/user_agent_stylesheet.h"

#include <cmath>
#include <tuple>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace weva;

namespace {

bool near(double a, double b, double eps = 1e-6) { return std::fabs(a - b) < eps; }

std::string longhand(const std::vector<ShorthandLonghand>& out, std::string_view name) {
    for (const ShorthandLonghand& l : out) {
        if (l.property == name) return l.value;
    }
    return "<missing>";
}

struct Styles : StyleProvider {
    CascadeEngine engine;
    NullStateProvider state;
    std::vector<std::unique_ptr<ComputedStyle>> owned;
    std::map<const Element*, ComputedStyle*> by_element;

    void compute_tree(const Element& e, const ComputedStyle* parent) {
        auto cs = std::make_unique<ComputedStyle>();
        engine.compute(e, state, parent, cs.get());
        ComputedStyle* raw = cs.get();
        owned.push_back(std::move(cs));
        by_element[&e] = raw;
        for (const Ref<Node>& c : e.children()) {
            if (c->node_type() == NodeType::Element) {
                compute_tree(static_cast<const Element&>(*c), raw);
            }
        }
    }
    const ComputedStyle* style_of(const Element& e) override {
        auto it = by_element.find(&e);
        return it == by_element.end() ? nullptr : it->second;
    }
};

struct RecordingBackend : RenderInterface {
    void begin_opacity_group(float) override {}
    void end_opacity_group() override {}
    struct Geometry {
        std::vector<Vertex> vertices;
        std::vector<uint32_t> indices;
    };
    struct Draw {
        Geometry geometry;
        uint64_t texture = 0;
    };
    std::map<uint64_t, Geometry> compiled;
    std::map<uint64_t, Vec2i> textures;
    std::vector<Draw> draws;
    uint64_t next = 1;

    GeometryHandle compile_geometry(const std::vector<Vertex>& v,
                                    const std::vector<uint32_t>& i) override {
        compiled[next] = {v, i};
        return GeometryHandle{next++};
    }
    void render_geometry(GeometryHandle g, Vec2, TextureHandle t) override {
        draws.push_back({compiled[g.id], t.id});
    }
    void release_geometry(GeometryHandle g) override { compiled.erase(g.id); }
    TextureHandle load_texture(std::string_view, Vec2i*) override { return {}; }
    std::map<uint64_t, std::vector<uint8_t>> texture_bytes;
    TextureHandle generate_texture(const std::vector<uint8_t>& rgba, Vec2i size) override {
        textures[next] = size;
        texture_bytes[next] = rgba;
        return TextureHandle{next++};
    }
    void release_texture(TextureHandle t) override { textures.erase(t.id); }
    void set_scissor(const Recti*) override {}
};

struct Fixture {
    SymbolTable symbols;
    Ref<Document> doc;
    std::vector<std::unique_ptr<Stylesheet>> sheets;
    Styles styles;
    BoxTree tree;
    LayoutContext ctx;
    MonoFontMetrics metrics;
    BoxId root = kNoBox;

    BoxId find(std::string_view id, BoxId from = -2) const {
        const BoxId start = from == -2 ? root : from;
        if (start == kNoBox) return kNoBox;
        const Box& b = tree[start];
        if (b.kind == BoxKind::Block && b.element && b.element->get_attribute("id") == id) return start;
        for (BoxId c : tree.children(start)) {
            const BoxId hit = find(id, c);
            if (hit != kNoBox) return hit;
        }
        return kNoBox;
    }

    Fixture() {
        auto ua = std::make_unique<Stylesheet>();
        CssParseError e;
        parse_stylesheet(user_agent_stylesheet_source(), false, ua.get(), &e);
        styles.engine.add_stylesheet(ua.get(), DeclarationOrigin::UserAgent);
        sheets.push_back(std::move(ua));
    }
    bool css(std::string_view c) {
        auto s = std::make_unique<Stylesheet>();
        CssParseError e;
        if (!parse_stylesheet(c, false, s.get(), &e)) return false;
        styles.engine.add_stylesheet(s.get(), DeclarationOrigin::Author);
        sheets.push_back(std::move(s));
        return true;
    }
    bool layout(std::string_view html, double vw = 1000, double vh = 600) {
        ctx.viewport_width_px = vw;
        ctx.viewport_height_px = vh;
        HtmlParseError he;
        ParseOptions o;
        o.strict = false;
        doc = parse_html(html, &symbols, o, &he);
        if (!doc) return false;
        for (const Ref<Node>& c : doc->children()) {
            if (c->node_type() == NodeType::Element) {
                styles.compute_tree(static_cast<const Element&>(*c), nullptr);
            }
        }
        BoxBuilder builder(&tree, &styles);
        root = builder.build_document(*doc);
        if (root == kNoBox) return false;
        BlockLayout bl(&tree, ctx, &metrics);
        bl.layout_root(root, vw, vh);
        run_positioning(&tree, root, ctx, &bl);
        return true;
    }
};

Rect bounds_of(const RecordingBackend::Geometry& g) {
    double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
    for (const Vertex& v : g.vertices) {
        x0 = std::min<double>(x0, v.position.x);
        y0 = std::min<double>(y0, v.position.y);
        x1 = std::max<double>(x1, v.position.x);
        y1 = std::max<double>(y1, v.position.y);
    }
    return Rect(x0, y0, x1 - x0, y1 - y0);
}

// The bounds of the SHAPE a mesh describes, discounting the coverage ramp an
// antialiased fill carries around it.
//
// A curved fill is emitted as the outline inset half a pixel at full alpha plus
// the same outline expanded half a pixel at zero, so neither ring is the shape:
// it lies exactly between them. Measuring the raw vertices would report every
// rounded box a pixel bigger than it is and turn "a 12px check mark" into 13.
Rect shape_bounds(const RecordingBackend::Geometry& g) {
    bool ramped = false;
    for (const Vertex& v : g.vertices) {
        if (v.color.a == 0.0f) ramped = true;
    }
    if (!ramped) return bounds_of(g);
    double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
    for (const Vertex& v : g.vertices) {
        if (v.color.a == 0.0f) continue;
        x0 = std::min<double>(x0, v.position.x);
        y0 = std::min<double>(y0, v.position.y);
        x1 = std::max<double>(x1, v.position.x);
        y1 = std::max<double>(y1, v.position.y);
    }
    // The solid ring is the inset one, so the shape is half a pixel outside it
    // -- to within the arc approximation. On a curve the inset runs along the
    // mitre, which is 0.5/cos(half a segment) long rather than 0.5, so this
    // recovers the shape to a few thousandths of a pixel and not exactly.
    return Rect(x0 - 0.5, y0 - 0.5, (x1 - x0) + 1.0, (y1 - y0) + 1.0);
}


// ---- background-image ---------------------------------------------------
//
// A 2x2 image with four unequal colours, so a flip or a transpose in the
// sampler shows up rather than cancelling out:
//     red   green
//     blue  white
const uint8_t k_quad_png[] = {
    137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82,
    0, 0, 0, 2, 0, 0, 0, 2, 8, 6, 0, 0, 0, 114, 182, 13,
    36, 0, 0, 0, 18, 73, 68, 65, 84, 120, 156, 99, 248, 207, 192, 240,
    31, 12, 129, 52, 24, 0, 0, 73, 200, 9, 247, 249, 171, 182, 13, 0,
    0, 0, 0, 73, 69, 78, 68, 174, 66, 96, 130,
};

// The store, fed from memory rather than from disk: the test is about
// sampling and sizing, and a fixture on disk would make it about paths too.
weva::ImageStore quad_store() {
    weva::ImageStore store;
    store.set_reader([](const std::string& path, std::vector<uint8_t>* out) {
        if (path != "quad.png") return false;
        out->assign(k_quad_png, k_quad_png + sizeof(k_quad_png));
        return true;
    });
    return store;
}

// The texel at (x, y) of a rasterized background, as RGBA.
struct Texel { int r, g, b, a; };
Texel texel_at(const std::vector<uint8_t>& rgba, int tex_w, int x, int y) {
    const size_t o = (static_cast<size_t>(y) * tex_w + x) * 4;
    return {rgba[o], rgba[o + 1], rgba[o + 2], rgba[o + 3]};
}

} // namespace

void test_replaced_image_cache() {
    ImageStore store;
    const auto reader = [](const std::string&, std::vector<uint8_t>* out) {
        out->assign(k_quad_png, k_quad_png + sizeof(k_quad_png));
        return true;
    };
    store.set_reader(reader);
    CHECK(!store.same_intrinsic_dimensions("quad.png", "copy.png"));
    CHECK(store.size() == 0); // The proof never loads an unseen resource.
    CHECK(store.get("quad.png") != nullptr);
    CHECK(!store.same_intrinsic_dimensions("quad.png", "copy.png"));
    CHECK(store.get("copy.png") != nullptr);
    CHECK(store.same_intrinsic_dimensions("quad.png", "copy.png"));
    CHECK(!store.same_intrinsic_dimensions("", "copy.png"));
    store.clear();
    CHECK(!store.same_intrinsic_dimensions("quad.png", "copy.png"));
    TextureCache cache;
    RecordingBackend retained;
    uint64_t previous = 0;
    const auto run = [&](std::string_view css, bool reuse, double viewport = 400,
                         double root_font = 16, double root_line = 19.2, double dpi = 96,
                         std::string_view src = "quad.png") {
        Fixture f;
        f.ctx.images = &store;
        f.ctx.root_font_size_px = root_font;
        f.ctx.root_line_height_px = root_line;
        f.ctx.dpi_pixels_per_inch = dpi;
        CHECK(f.css(std::string("html,body{margin:0}img{display:block;box-sizing:content-box;"
                                "width:40px;height:30px}") + std::string(css)));
        const std::string html = "<body><img src='" + std::string(src) + "'><img src='" +
                                  std::string(src) + "'></body>";
        CHECK(f.layout(html,viewport,300));
        retained.draws.clear();
        PaintContext p; p.images=&store; p.backend=&retained; p.texture_cache=&cache;
        cache.begin_pass();
        paint_tree(f.tree,f.root,f.ctx,p);
        cache.end_pass(&retained);
        RecordingBackend fresh;
        p.backend=&fresh; p.texture_cache=nullptr;
        paint_tree(f.tree,f.root,f.ctx,p);
        CHECK(retained.draws.size() == fresh.draws.size());
        size_t image_draws = 0;
        uint64_t image_texture = 0;
        for (size_t i=0; i<std::min(retained.draws.size(),fresh.draws.size()); ++i) {
            const auto& a=retained.draws[i]; const auto& b=fresh.draws[i];
            CHECK(a.geometry.indices == b.geometry.indices);
            CHECK(a.geometry.vertices.size() == b.geometry.vertices.size());
            for (size_t v=0; v<std::min(a.geometry.vertices.size(),b.geometry.vertices.size()); ++v) {
                const Vertex& av=a.geometry.vertices[v]; const Vertex& bv=b.geometry.vertices[v];
                CHECK(av.position.x==bv.position.x && av.position.y==bv.position.y &&
                      av.tex_coord.x==bv.tex_coord.x && av.tex_coord.y==bv.tex_coord.y &&
                      av.color.r==bv.color.r && av.color.g==bv.color.g &&
                      av.color.b==bv.color.b && av.color.a==bv.color.a);
            }
            CHECK((a.texture != 0) == (b.texture != 0));
            if (a.texture) {
                CHECK(retained.texture_bytes[a.texture] == fresh.texture_bytes[b.texture]);
                CHECK(retained.textures[a.texture].x == fresh.textures[b.texture].x);
                CHECK(retained.textures[a.texture].y == fresh.textures[b.texture].y);
                if (image_texture) CHECK(image_texture == a.texture); // identical images share
                image_texture = a.texture;
                ++image_draws;
            }
        }
        CHECK(image_draws == 2);
        CHECK(image_texture != 0);
        if (previous) CHECK((image_texture == previous) == reuse);
        previous = image_texture;
        CHECK(cache.size() == 1 && retained.textures.size() == 1);
    };
    run("",false);
    run("",true);
    run("img{opacity:.5;transform:translateX(7px);border-radius:8px}",true);
    run("img{padding:3px;border:2px solid red}",true);
    for (const char* css : {"img{object-fit:contain}","img{object-fit:cover}",
            "img{object-fit:none}","img{object-fit:scale-down}",
            "img{object-fit:none;object-position:0% 100%}",
            "img{object-fit:none;object-position:1em 1rem}",
            "img{object-fit:none;object-position:1em 1rem;font-size:20px}",
            "img{width:40.0001px}","img{width:40.0002px}",
            "img{height:31px}","img{filter:brightness(.7)}",
            "body{filter:brightness(.8)}img{filter:opacity(.6)}"}) {
        run(css,false); run(css,true);
    }
    const char* units="img{object-fit:none;object-position:calc(1vw + 1rem) calc(1rlh + 1in)}";
    run(units,false);
    run(units,false,420);
    run(units,false,420,18);
    run(units,false,420,18,22);
    run(units,false,420,18,22,120);
    run(units,false,420,18,22,120,"other.png");
    run(units,true,420,18,22,120,"other.png");
    run("",false);
    // Closing a screen releases GPU textures, but the bounded pixel cache
    // must keep the downsample so reopening can upload without resampling.
    const size_t raster_bytes = shared_raster_bytes();
    CHECK(raster_bytes > 0);
    cache.release_all(&retained);
    run("",false);
    CHECK(shared_raster_bytes() == raster_bytes);
    store.clear(); run("",false);
    store.set_base_path("different"); run("",false);
    store.set_base_path("different"); run("",true);
    store.set_reader(reader); run("",false);
    store=ImageStore{}; store.set_reader(reader); run("",false);
    const uint8_t alternative_png[] = {
        137,80,78,71,13,10,26,10,0,0,0,13,73,72,68,82,0,0,0,2,0,0,0,1,8,6,0,0,0,
        244,34,127,138,0,0,0,17,73,68,65,84,120,156,99,248,223,192,240,159,225,255,
        255,6,0,21,247,4,253,191,252,42,226,0,0,0,0,73,69,78,68,174,66,96,130
    };
    const auto original_pixels=retained.texture_bytes[previous];
    store.set_reader([&](const std::string&,std::vector<uint8_t>* out) {
        out->assign(alternative_png,alternative_png+sizeof(alternative_png)); return true;
    });
    run("",false);
    CHECK(retained.texture_bytes[previous] != original_pixels);
    // Cached failures do not keep the old texture alive. Reappearance has to
    // produce a new handle; the cache must also release everything when unused.
    store.set_reader([](const std::string&,std::vector<uint8_t>*) { return false; });
    Fixture missing; missing.ctx.images=&store;
    CHECK(missing.layout("<body><img src='quad.png' style='width:40px;height:30px'></body>"));
    PaintContext p; p.images=&store; p.backend=&retained; p.texture_cache=&cache;
    cache.begin_pass(); retained.draws.clear();
    paint_tree(missing.tree,missing.root,missing.ctx,p);
    cache.end_pass(&retained);
    CHECK(cache.size()==0 && retained.textures.empty());
    store.set_reader(reader); run("",false);
    cache.release_all(&retained);
    CHECK(retained.textures.empty());

    // Public resource resets must schedule an update even on an idle document.
    weva_config cfg{}; cfg.viewport_width=100; cfg.viewport_height=100; cfg.use_user_agent_stylesheet=1;
    const auto doc=weva_document_create(&cfg);
    struct Asset { const uint8_t* bytes; size_t size; } other{alternative_png,sizeof(alternative_png)};
    const auto asset_reader=[](void* user,const char* path,uint8_t* out,size_t capacity)->size_t {
        if (std::strstr(path,"missing")) return 0;
        const auto& alternate=*static_cast<Asset*>(user);
        const bool changed=std::strstr(path,"other")!=nullptr;
        const auto* bytes=changed ? alternate.bytes : k_quad_png;
        const size_t size=changed ? alternate.size : sizeof(k_quad_png);
        if (out && capacity>=size) std::memcpy(out,bytes,size);
        return size;
    };
    weva_document_set_asset_reader(doc,asset_reader,&other);
    const char* html="<body><img src='quad.png' style='display:block;width:40px;height:30px'></body>";
    CHECK(weva_document_load_html(doc,html,std::strlen(html))==WEVA_OK);
    CHECK(weva_document_update(doc,0)==WEVA_OK);
    size_t draw_count=0;
    weva_document_draws(doc,&draw_count);
    CHECK(draw_count>0);
    const auto pixels = [&]() {
        size_t count=0; const auto* draws=weva_document_draws(doc,&count);
        uint64_t texture=0;
        for (size_t i=0;i<count;++i) if (draws[i].texture_id) {texture=draws[i].texture_id;break;}
        const auto* textures=weva_document_textures(doc,&count);
        for (size_t i=0;i<count;++i) if (textures[i].id==texture)
            return std::vector<uint8_t>(textures[i].rgba,textures[i].rgba+textures[i].width*textures[i].height*4);
        return std::vector<uint8_t>();
    };
    const auto first_pixels=pixels();
    CHECK(!first_pixels.empty());
    const auto img=weva_document_query(doc,"img");
    weva_element_set_attribute(doc,img,"src","other.png");
    CHECK(weva_document_update(doc,0)==WEVA_OK);
    CHECK(!pixels().empty() && pixels()!=first_pixels);
    auto serial=weva_document_draw_serial(doc);
    weva_element_set_attribute(doc,img,"src","other.png");
    CHECK(weva_document_update(doc,0)==WEVA_OK);
    CHECK(weva_document_draw_serial(doc)==serial);
    weva_element_set_attribute(doc,img,"src",nullptr);
    CHECK(weva_document_update(doc,0)==WEVA_OK);
    CHECK(pixels().empty());
    weva_element_set_attribute(doc,img,"src","quad.png");
    CHECK(weva_document_update(doc,0)==WEVA_OK);
    CHECK(pixels()==first_pixels);
    weva_element_set_attribute(doc,img,"src","quad-copy.png");
    CHECK(weva_document_update(doc,0)==WEVA_OK); // Populate the second URL.
    weva_element_set_attribute(doc,img,"src","quad.png");
    CHECK(weva_document_update(doc,0)==WEVA_OK);
    CHECK(pixels()==first_pixels);
    weva_element_change image_changes[4]{};
    const auto image_change_count=weva_document_changed_elements(doc,image_changes,4);
    CHECK(image_change_count==1);
    CHECK(image_changes[0].kind==WEVA_CHANGE_PAINT);
    serial=weva_document_draw_serial(doc);
    weva_document_set_base_path(doc,"missing");
    CHECK(weva_document_draw_serial(doc)==serial); // publication is deferred
    CHECK(weva_document_update(doc,0)==WEVA_OK);
    CHECK(weva_document_draw_serial(doc)!=serial);
    CHECK(weva_document_missing_assets(doc,nullptr,0)>0);
    {
        // ABI 38: the return is the byte length, so the two-call convention
        // works. It returned the COUNT before, which meant sizing a buffer by
        // it truncated the paths -- both shipped callers had guessed a size
        // instead. A buffer of exactly size+1 must come back whole.
        const size_t bytes=weva_document_missing_assets(doc,nullptr,0);
        std::vector<char> names(bytes+1,'x');
        CHECK(weva_document_missing_assets(doc,names.data(),names.size())==bytes);
        CHECK(std::strlen(names.data())==bytes);
        CHECK(names[bytes]=='\0');
        // ...and a short buffer truncates without overrunning.
        std::vector<char> small(4,'x');
        CHECK(weva_document_missing_assets(doc,small.data(),small.size())==bytes);
        CHECK(std::strlen(small.data())==3);
    }
    weva_document_set_base_path(doc,"present");
    CHECK(weva_document_update(doc,0)==WEVA_OK);
    CHECK(weva_document_missing_assets(doc,nullptr,0)==0);
    serial=weva_document_draw_serial(doc);
    weva_document_set_base_path(doc,"present");
    CHECK(weva_document_update(doc,0)==WEVA_OK);
    CHECK(weva_document_draw_serial(doc)==serial);
    weva_document_set_asset_reader(doc,nullptr,nullptr);
    CHECK(weva_document_update(doc,0)==WEVA_OK);
    CHECK(weva_document_draw_serial(doc)!=serial);
    CHECK(weva_document_missing_assets(doc,nullptr,0)>0);
    weva_document_destroy(doc);

    const auto siblings=weva_document_create(&cfg);
    weva_document_set_asset_reader(siblings,asset_reader,&other);
    const char* sibling_html="<body><img id=first src=quad.png><img id=second src=quad.png></body>";
    const char* sibling_css="img{display:block;width:40px;height:30px}"
        "img:nth-last-child(1 of [src='quad.png']){width:50px}";
    weva_document_add_css(siblings,sibling_css,std::strlen(sibling_css));
    weva_document_load_html(siblings,sibling_html,std::strlen(sibling_html));
    CHECK(weva_document_update(siblings,0)==WEVA_OK);
    const auto first=weva_document_query(siblings,"#first"), second=weva_document_query(siblings,"#second");
    for (const char* source : {"other.png","quad.png",static_cast<const char*>(nullptr)}) {
        weva_element_set_attribute(siblings,second,"src",source);
        CHECK(weva_document_update(siblings,0)==WEVA_OK);
        char width[32]{};
        weva_element_computed_style(siblings,first,"width",width,sizeof(width));
        CHECK(std::strcmp(width,source && std::strcmp(source,"quad.png")==0 ? "40px" : "50px")==0);
    }
    weva_document_destroy(siblings);
}

// A background or mask drawn from an image keeps its pixels in the shared
// cache as one drawn from a gradient does: a screen that comes back after its
// textures were released uploads them instead of resampling the source.
void test_image_background_shared_raster() {
    ImageStore store;
    bool readable = true;
    store.set_reader([&readable](const std::string&, std::vector<uint8_t>* out) {
        if (!readable) return false;
        out->assign(k_quad_png, k_quad_png + sizeof(k_quad_png));
        return true;
    });
    TextureCache cache;
    RecordingBackend retained;
    // Paints one box, and returns the pixels of the texture it drew with.
    const auto run = [&](std::string_view css) {
        Fixture f;
        f.ctx.images = &store;
        CHECK(f.css("html,body{margin:0}div{width:40px;height:30px;" + std::string(css) + "}"));
        CHECK(f.layout("<body><div></div></body>", 400, 300));
        retained.draws.clear();
        PaintContext p;
        p.images = &store;
        p.backend = &retained;
        p.texture_cache = &cache;
        cache.begin_pass();
        paint_tree(f.tree, f.root, f.ctx, p);
        cache.end_pass(&retained);
        std::vector<uint8_t> pixels;
        for (const RecordingBackend::Draw& d : retained.draws) {
            if (d.texture) pixels = retained.texture_bytes[d.texture];
        }
        return pixels;
    };
    for (const char* css : {"background-image:url(quad.png);background-size:100% 100%",
                            "background-color:red;mask-image:url(quad.png);mask-size:100% 100%"}) {
        readable = true;
        store.clear();
        cache.release_all(&retained);
        const size_t before = shared_raster_bytes();
        const std::vector<uint8_t> first = run(css);
        CHECK(!first.empty());
        const size_t kept = shared_raster_bytes();
        CHECK(kept > before);
        // The screen closes. Reopening it rasterizes nothing and draws the same.
        cache.release_all(&retained);
        CHECK(run(css) == first);
        CHECK(shared_raster_bytes() == kept);
        // A reloaded image is a new picture, whatever its URL says.
        store.clear();
        cache.release_all(&retained);
        CHECK(run(css) == first);
        const size_t reloaded = shared_raster_bytes();
        CHECK(reloaded > kept);
        // One that has not decoded has no pixels to name, and is not kept.
        readable = false;
        store.clear();
        cache.release_all(&retained);
        run(css);
        CHECK(shared_raster_bytes() == reloaded);
    }
    cache.release_all(&retained);
}

void test_image_axis_raster_equivalence() {
    LayoutContext ctx;
    BackgroundLayer clear;
    clear.is_gradient = true;
    CHECK(parse_gradient("linear-gradient(transparent, transparent)", LinearColor::black(), &clear.gradient));
    DecodedImage image;
    image.width = 127; image.height = 93;
    image.rgba.resize(static_cast<size_t>(image.width) * image.height * 4);
    uint32_t noise = 0xa7156c23;
    for (auto& byte : image.rgba) {
        noise = noise * 1664525u + 1013904223u;
        byte = static_cast<uint8_t>(noise >> 24);
    }
    // The transparent upper layer forces the scalar, multilayer sampler.
    // Random alpha includes invisible RGB and partial-alpha edge filtering.
    // Cover/contain, fractional positioning, unequal scales, clamped edges,
    // repeats and wider footprints also exercise the generic path's boundary.
    for (const char* sizing : {"cover", "contain", "100%"}) {
        for (const char* position : {"0%", "37.25%", "100%"}) {
            for (const auto& size : {std::pair<int, int>{127, 93}, {255, 189}, {49, 31}, {32, 24}, {15, 9}, {190, 29}}) {
                for (const bool repeat : {false, true}) {
                    BackgroundLayer layer;
                    layer.image = &image; layer.size_x = sizing;
                    layer.size_y = std::string_view(sizing) == "100%" ? "100%" : "auto";
                    layer.pos_x = layer.pos_y = position;
                    layer.repeat_x = layer.repeat_y = repeat;
                    std::vector<uint8_t> direct, scalar;
                    rasterize_background({layer}, LinearColor::transparent(), size.first + .25, size.second + .75,
                                         size.first, size.second, ctx, 16, &direct);
                    rasterize_background({clear, layer}, LinearColor::transparent(), size.first + .25, size.second + .75,
                                         size.first, size.second, ctx, 16, &scalar);
                    CHECK(direct == scalar);
                }
            }
        }
    }

    // Portrait artwork contained in a wide panel leaves substantial margins.
    // Those empty rows/columns must skip filtering, while pixels beside the
    // fractional tile boundary retain the scalar compositor's exact coverage
    // and premultiplied-alpha filter. This is a first-use image raster, not a
    // cache-reopen or a lower-resolution approximation.
    image.width = 1024; image.height = 1536;
    image.rgba.resize(static_cast<size_t>(image.width) * image.height * 4);
    for (auto& byte : image.rgba) {
        noise = noise * 1664525u + 1013904223u;
        byte = static_cast<uint8_t>(noise >> 24);
    }
    for (const auto& size : {std::pair<int, int>{936, 830}, {830, 936}}) {
        for (const char* position : {"0%", "37.25%", "100%"}) {
            BackgroundLayer layer;
            layer.image = &image;
            layer.size_x = "contain";
            layer.pos_x = layer.pos_y = position;
            layer.repeat_x = layer.repeat_y = false;
            std::vector<uint8_t> direct, scalar;
            rasterize_background({layer}, LinearColor::transparent(), size.first + .25, size.second + .75,
                                 size.first, size.second, ctx, 16, &direct);
            rasterize_background({clear, layer}, LinearColor::transparent(), size.first + .25, size.second + .75,
                                 size.first, size.second, ctx, 16, &scalar);
            CHECK(direct == scalar);
            size_t empty = 0, covered = 0;
            for (size_t i = 0; i < direct.size(); i += 4) {
                if (direct[i + 3]) ++covered;
                else if (!direct[i] && !direct[i + 1] && !direct[i + 2]) ++empty;
            }
            CHECK(empty > static_cast<size_t>(size.first) * size.second / 10);
            CHECK(covered > static_cast<size_t>(size.first) * size.second / 4);
        }
    }

    // Small thumbnails of a large image have filter footprints wider than
    // four source pixels. Preserve exact scalar filtering at fractional
    // edges, with both transparent margins and cropped cover sizing.
    image.width = 960; image.height = 540;
    image.rgba.resize(static_cast<size_t>(image.width) * image.height * 4);
    for (auto& byte : image.rgba) {
        noise = noise * 1664525u + 1013904223u;
        byte = static_cast<uint8_t>(noise >> 24);
    }
    for (const char* sizing : {"cover", "contain"}) {
        for (const auto& size : {std::pair<int, int>{112, 63}, {28, 28}, {1, 1}}) {
            for (const char* position : {"0%", "37.25%", "100%"}) {
                BackgroundLayer layer;
                layer.image = &image; layer.size_x = sizing;
                layer.pos_x = layer.pos_y = position;
                layer.repeat_x = layer.repeat_y = false;
                std::vector<uint8_t> direct, scalar;
                rasterize_background({layer}, LinearColor::transparent(), size.first + .25, size.second + .75,
                                     size.first, size.second, ctx, 16, &direct);
                rasterize_background({clear, layer}, LinearColor::transparent(), size.first + .25, size.second + .75,
                                     size.first, size.second, ctx, 16, &scalar);
                CHECK(direct == scalar);
            }
        }
    }

    // An unusually wide source exceeds the bounded axis tap storage. The
    // scalar fallback must still produce the complete, identically filtered
    // image, rather than using a truncated preparation.
    image.width = 70000; image.height = 1;
    image.rgba.resize(static_cast<size_t>(image.width) * 4);
    BackgroundLayer wide;
    wide.image = &image; wide.size_x = wide.size_y = "100%";
    wide.repeat_x = wide.repeat_y = false;
    std::vector<uint8_t> bounded, scalar;
    rasterize_background({wide}, LinearColor::transparent(), 1, 1, 1, 1, ctx, 16, &bounded);
    rasterize_background({clear, wide}, LinearColor::transparent(), 1, 1, 1, 1, ctx, 16, &scalar);
    CHECK(bounded == scalar);
}

void test_background_image() {
    weva::ImageStore store = quad_store();
    const weva::DecodedImage* image = store.get("quad.png");
    CHECK(image != nullptr);
    if (!image) return;
    CHECK(image->width == 2 && image->height == 2);

    // A miss is cached as a miss, and answers null rather than reopening.
    CHECK(store.get("missing.png") == nullptr);
    CHECK(store.get("missing.png") == nullptr);

    LayoutContext ctx;
    ctx.viewport_width_px = 400;
    ctx.viewport_height_px = 300;

    // Minification must integrate detail rather than selecting one source
    // texel. Hidden RGB must not contaminate the visible edge during filtering.
    const auto filtered = [&](const DecodedImage& input, int width, int height) {
        BackgroundLayer layer;
        layer.image = &input; layer.size_x = "cover";
        layer.repeat_x = layer.repeat_y = false;
        std::vector<uint8_t> pixels;
        rasterize_background({layer}, LinearColor::transparent(), width, height,
                             width, height, ctx, 16, &pixels);
        return pixels;
    };
    {
        const auto reduced = filtered(*image, 1, 1);
        for (int channel = 0; channel < 3; ++channel) CHECK(std::abs(reduced[channel] - 128) <= 1);
        CHECK(reduced[3] == 255);
        DecodedImage transparent = *image;
        transparent.rgba = {255,0,0,255, 0,0,255,0, 0,0,255,0, 0,0,255,0};
        const auto edge = filtered(transparent, 1, 1);
        CHECK(edge[0] == 255 && edge[1] == 0 && edge[2] == 0);
        CHECK(std::abs(edge[3] - 64) <= 1);
        const auto enlarged = filtered(transparent, 8, 8);
        const auto middle = texel_at(enlarged, 8, 3, 1);
        CHECK(middle.r == 255 && middle.b == 0 && middle.a > 100 && middle.a < 240);
    }
    {
        DecodedImage checks;
        checks.width = checks.height = 32;
        checks.rgba.resize(32 * 32 * 4);
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            auto* p = checks.rgba.data() + (y * 32 + x) * 4;
            p[0] = p[1] = p[2] = (x + y) % 2 ? 255 : 0; p[3] = 255;
        }
        const auto reduced = filtered(checks, 3, 3);
        for (size_t i = 0; i < reduced.size(); i += 4) {
            CHECK(std::abs(reduced[i] - 128) <= 2);
            CHECK(reduced[i] == reduced[i + 1] && reduced[i] == reduced[i + 2] && reduced[i + 3] == 255);
        }
        CHECK(filtered(checks, 32, 32) == checks.rgba);
    }

    // Prepared block sums must preserve the scalar area filter, including
    // fractional footprints, partial edge blocks and transparent RGB. The
    // retained original pixels also serve ordinary sizing and magnification.
    for (const int source_width : {512, 509}) {
        DecodedImage scalar;
        scalar.width = source_width; scalar.height = 387;
        scalar.rgba.resize(static_cast<size_t>(scalar.width) * scalar.height * 4);
        uint32_t noise = 0x12345678;
        for (auto& value : scalar.rgba) {
            noise = noise * 1664525u + 1013904223u;
            value = static_cast<uint8_t>(noise >> 24);
        }
        auto prepared = scalar;
        prepare_image_sampling(prepared);
        CHECK(!prepared.block_sums.empty() && prepared.rgba == scalar.rgba);
        CHECK(prepared.block_sums.size() * sizeof(uint64_t) < prepared.rgba.size() / 6);
        for (const auto& size : {std::pair<int, int>{1, 1}, {17, 23}, {32, 32}, {63, 17}, {250, 19}, {520, 400}}) {
            const auto expected = filtered(scalar, size.first, size.second);
            const auto actual = filtered(prepared, size.first, size.second);
            CHECK(expected.size() == actual.size());
            int error = 0;
            for (size_t i = 0; i < actual.size(); ++i)
                error = std::max(error, std::abs(static_cast<int>(actual[i]) - expected[i]));
            CHECK(error <= 1); // floating summation order may round a byte at a tie
        }
    }

    // ---- `background-size: cover` on a square box ----------------------
    //
    // The image is square and so is the box, so cover scales it to exactly
    // the box: each of the four texels is one quadrant, and which colour
    // lands in which corner is the whole assertion.
    {
        BackgroundLayer layer;
        layer.is_gradient = false;
        layer.image = image;
        layer.size_x = "cover";
        layer.repeat_x = layer.repeat_y = false;
        std::vector<uint8_t> rgba;
        rasterize_background({layer}, LinearColor{0, 0, 0, 0}, 40, 40, 40, 40, ctx, 16, &rgba);

        const Texel tl = texel_at(rgba, 40, 5, 5);
        const Texel tr = texel_at(rgba, 40, 35, 5);
        const Texel bl = texel_at(rgba, 40, 5, 35);
        const Texel br = texel_at(rgba, 40, 35, 35);
        CHECK(tl.r > 200 && tl.g < 50 && tl.b < 50);                 // red, top left
        CHECK(tr.g > 200 && tr.r < 50 && tr.b < 50);                 // green, top right
        CHECK(bl.b > 200 && bl.r < 50 && bl.g < 50);                 // blue, bottom left
        CHECK(br.r > 200 && br.g > 200 && br.b > 200);               // white, bottom right
    }

    // ---- the intrinsic size, when nothing says otherwise ---------------
    //
    // `auto` means the image's OWN size, so a 2x2 image in a 40x40 box
    // occupies four texels in the corner and leaves the rest transparent --
    // which is exactly what distinguishes it from a gradient, whose `auto` is
    // the painting area.
    {
        BackgroundLayer layer;
        layer.image = image;
        layer.repeat_x = layer.repeat_y = false;
        std::vector<uint8_t> rgba;
        rasterize_background({layer}, LinearColor{0, 0, 0, 0}, 40, 40, 40, 40, ctx, 16, &rgba);
        CHECK(texel_at(rgba, 40, 0, 0).r > 200);        // the image is here
        CHECK(texel_at(rgba, 40, 20, 20).a == 0);       // and nowhere else
    }

    // ---- repeat tiles it ------------------------------------------------
    {
        BackgroundLayer layer;
        layer.image = image;
        layer.repeat_x = layer.repeat_y = true;
        std::vector<uint8_t> rgba;
        rasterize_background({layer}, LinearColor{0, 0, 0, 0}, 40, 40, 40, 40, ctx, 16, &rgba);
        // Every texel is covered, and the pattern repeats every 2px.
        CHECK(texel_at(rgba, 40, 20, 20).a == 255);
        CHECK(texel_at(rgba, 40, 0, 0).r == texel_at(rgba, 40, 2, 2).r);
        CHECK(texel_at(rgba, 40, 1, 0).g == texel_at(rgba, 40, 3, 0).g);
    }

    // ---- one explicit axis sets the other from the aspect ratio ---------
    {
        BackgroundLayer layer;
        layer.image = image;
        layer.size_x = "20px";
        layer.repeat_x = layer.repeat_y = false;
        std::vector<uint8_t> rgba;
        rasterize_background({layer}, LinearColor{0, 0, 0, 0}, 40, 40, 40, 40, ctx, 16, &rgba);
        // Square image, so a 20px width is a 20px height: covered at (19,19),
        // clear just past it.
        CHECK(texel_at(rgba, 40, 19, 19).a == 255);
        CHECK(texel_at(rgba, 40, 21, 21).a == 0);
    }

    // ---- an image layer composites OVER the background colour ----------
    {
        BackgroundLayer layer;
        layer.image = image;
        layer.size_x = "cover";
        layer.repeat_x = layer.repeat_y = false;
        std::vector<uint8_t> rgba;
        // Opaque black underneath; the image is opaque, so it wins everywhere.
        rasterize_background({layer}, LinearColor{0, 0, 0, 1}, 40, 40, 40, 40, ctx, 16, &rgba);
        CHECK(texel_at(rgba, 40, 5, 5).r > 200);
    }

    // ---- a layer whose image failed to load paints nothing --------------
    //
    // The engine drew a flat fill for every image before this existed, and a
    // missing file has to keep doing exactly that rather than a black box.
    {
        BackgroundLayer layer;
        layer.image = nullptr;
        layer.url = "missing.png";
        std::vector<uint8_t> rgba;
        rasterize_background({layer}, LinearColor{0, 0, 0, 0}, 8, 8, 8, 8, ctx, 16, &rgba);
        CHECK(texel_at(rgba, 8, 4, 4).a == 0);
    }

    // ---- the base path ---------------------------------------------------
    weva::ImageStore paths;
    paths.set_base_path("/assets/ui");
    CHECK_EQ(paths.resolve("gem.png"), std::string("/assets/ui/gem.png"));
    CHECK_EQ(paths.resolve("res://icons/gem.png"), std::string("res://icons/gem.png"));
    CHECK_EQ(paths.resolve("/absolute/gem.png"), std::string("/absolute/gem.png"));
    paths.set_base_path("/assets/ui/");
    CHECK_EQ(paths.resolve("gem.png"), std::string("/assets/ui/gem.png"));
}


// ---- <img> as a replaced element ---------------------------------------
//
// A replaced element's `auto` width is its INTRINSIC width, and nothing else
// in layout can supply one -- so before the image store reached layout, every
// <img> laid out at zero and was invisible whatever its src said.
void test_replaced_img() {
    weva::ImageStore store = quad_store();   // the 2x2 red/green/blue/white PNG

    // Replaced content must remain above its own solid background. Checking
    // texture identities alone misses a later fill that hides the picture.
    for (const char* extra : {"", "border-radius:8px", "padding:4px;border:2px solid blue",
                              "opacity:.5", "transform:translateX(7px)",
                              "border-radius:8px;overflow:hidden"}) {
        Fixture f;
        f.ctx.images = &store;
        CHECK(f.css(std::string("html,body{margin:0}img{display:block;width:40px;"
                                "height:40px;background:yellow;") + extra + "}"));
        CHECK(f.layout("<body><img src='quad.png'></body>", 100, 100));
        RecordingBackend backend;
        PaintContext p; p.images = &store; p.backend = &backend;
        paint_tree(f.tree, f.root, f.ctx, p);
        size_t fill = backend.draws.size(), picture = backend.draws.size();
        for (size_t i = 0; i < backend.draws.size(); ++i) {
            const auto& draw = backend.draws[i];
            if (draw.texture) picture = std::min(picture, i);
            else for (const Vertex& v : draw.geometry.vertices) {
                if (v.color.r == 1 && v.color.g == 1 && v.color.b == 0 && v.color.a > 0)
                    fill = std::min(fill, i);
            }
        }
        CHECK(fill < backend.draws.size());
        CHECK(picture < backend.draws.size());
        CHECK(fill < picture);
    }

    struct Sized { double w, h; };
    const auto lay_out = [&](const char* css, const char* html) -> Sized {
        Fixture f;
        f.ctx.images = &store;
        if (css[0] != 0) f.css(css);
        if (!f.layout(html, 400, 300)) return {-2, -2};
        for (BoxId i = 0; i < static_cast<BoxId>(f.tree.size()); ++i) {
            const Box& b = f.tree[i];
            if (b.element && b.element->tag_name() == "img") return {b.width, b.height};
        }
        return {-1, -1};
    };

    // No width or height: the image's own size.
    {
        const Sized s = lay_out("", "<body><img src='quad.png'></body>");
        CHECK(near(s.w, 2) && near(s.h, 2));
    }

    // A stated width, auto height: the height follows the intrinsic ratio.
    // Every `img { width: 100% }` in every stylesheet relies on this, and it
    // is the case most likely to be got wrong.
    {
        const Sized s = lay_out("img { width: 40px }", "<body><img src='quad.png'></body>");
        CHECK(near(s.w, 40));
        CHECK(near(s.h, 40));   // a square image, so the ratio is 1
    }

    // A stated height, auto width: the ratio supplies the width.
    {
        const Sized s = lay_out("img { height: 30px }", "<body><img src='quad.png'></body>");
        CHECK(near(s.w, 30) && near(s.h, 30));
    }

    // Both stated: neither is touched, ratio or no ratio.
    {
        const Sized s = lay_out("img { width: 50px; height: 10px }",
                                "<body><img src='quad.png'></body>");
        CHECK(near(s.w, 50) && near(s.h, 10));
    }

    // A src that resolves to nothing keeps the old behaviour rather than
    // inventing a size.
    {
        const Sized s = lay_out("", "<body><img src='missing.png'></body>");
        CHECK(near(s.w, 0) && near(s.h, 0));
    }
    {
        const Sized s = lay_out("", "<body><img></body>");
        CHECK(near(s.w, 0) && near(s.h, 0));
    }

    // Replaced content supplies intrinsic contributions even though an img
    // has no DOM children. Flex's content-size probe used to return zero,
    // then its reflow erased the height as well.
    struct FlexImage { const char* css; double width, height; };
    const FlexImage flex_images[] = {
        {"section{display:flex;align-items:center;width:100px}", 2, 2},
        {"section{display:flex;align-items:center;width:100px}img{height:30px}", 30, 30},
        {"section{display:flex;align-items:center;width:100px}img{flex:1}", 100, 100},
        {"section{display:flex;align-items:center;width:100px}img{flex-basis:20px}", 20, 20},
        {"section{display:flex;align-items:center;width:1px}", 2, 2},
        {"section{display:flex;align-items:center;width:1px}img{min-width:0}", 1, 1},
        {"section{display:flex;align-items:center;width:100px}img{padding:3px;border:2px solid}", 12, 12},
        {"section{display:flex;align-items:center;width:100px}img{width:50%}", 50, 50},
        {"section{display:flex;flex-direction:column;align-items:center;width:100px}", 2, 2},
        {"section{display:grid;grid-template-columns:1fr 1fr;width:2px}", 2, 2},
        {"section{display:grid;grid-template-columns:1fr 1fr;width:2px}img{max-width:100%}", 1, 1},
        {"section{display:grid;grid-template-columns:1fr 1fr;width:2px}img{width:100%}", 1, 1},
    };
    for (const auto& row : flex_images) {
        const Sized s = lay_out(row.css, "<body><section><img src='quad.png'></section></body>");
        CHECK(near(s.w, row.width));
        CHECK(near(s.h, row.height));
    }
    // Nor does an image that may shrink keep the box around it from it.
    Fixture card;
    card.ctx.images = &store;
    CHECK(card.css("section{display:grid;grid-template-columns:1fr 1fr;width:2px}img{display:block;max-width:100%}"));
    CHECK(card.layout("<body><section><div id=card><img src='quad.png'></div></section></body>"));
    CHECK(near(card.tree[card.find("card")].width, 1));
}

// A small change beside or on a picture lays out what a fresh page does.
void test_abi_incremental_images() {
    const auto reader = [](void*, const char*, uint8_t* out, size_t capacity) -> size_t {
        if (out && capacity >= sizeof(k_quad_png)) std::memcpy(out, k_quad_png, sizeof(k_quad_png));
        return sizeof(k_quad_png);
    };
    struct Step { const char* target; const char* style; };
    const Step steps[] = {{"#t", "width:30px;height:12px"}, {"#i", "max-width:9px"}, {"#t", "height:40px"}, {"#i", "min-height:20px"},
                          {"#t", "width:70px"}, {"#i", "aspect-ratio:2;width:20px"}, {"#i", "margin:auto"}, {"#t", ""}, {"#i", ""}};
    const std::string html = "<main><section><div id=t></div><div class=p><img id=i src=q.png></div><img src=q.png><b>text</b></section></main>"
                             "<p>below</p><p>below</p><p>below</p><p>below</p>";
    const auto open = [&](const std::string& css) {
        weva_config cfg{};
        cfg.viewport_width = 200; cfg.viewport_height = 200; cfg.use_user_agent_stylesheet = 1;
        const weva_document_t doc = weva_document_create(&cfg);
        weva_document_set_asset_reader(doc, reader, nullptr);
        weva_document_add_css(doc, css.data(), css.size());
        CHECK(weva_document_load_html(doc, html.data(), html.size()) == WEVA_OK);
        return doc;
    };
    const auto boxes = [](weva_document_t doc) {
        weva_element_t all[64];
        std::string out;
        const size_t count = weva_document_query_all(doc, "*", all, 64);
        for (size_t i = 0; i < count; ++i) {
            double x = 0, y = 0, w = 0, h = 0;
            weva_element_bounds(doc, all[i], &x, &y, &w, &h);
            char line[96];
            std::snprintf(line, sizeof(line), "%.3f,%.3f %.3fx%.3f\n", x, y, w, h);
            out += line;
        }
        return out;
    };
    for (const char* layout : {"", "display:flex", "display:flex;height:50px", "display:flex;flex-direction:column", "display:grid",
                               "display:flex;flex-direction:column;align-items:center", "display:flex;width:80px;aspect-ratio:3",
                               "display:grid;grid-template-columns:auto 1fr;width:90px", "position:absolute;max-width:60px"}) {
        for (const char* inner : {"", "display:flex", "display:flex;flex-direction:column;aspect-ratio:3", "height:50%"}) {
            const std::string css = std::string("body{margin:0;font:10px/12px monospace}img{max-width:100%}section{") + layout + "}.p{" + inner + "}";
            const weva_document_t live = open(css);
            CHECK(weva_document_update(live, 0) == WEVA_OK);
            for (size_t n = 0; n < sizeof(steps) / sizeof(steps[0]); ++n) {
                weva_element_set_attribute(live, weva_document_query(live, steps[n].target), "style", steps[n].style);
                CHECK(weva_document_update(live, 0) == WEVA_OK);
                const weva_document_t fresh = open(css);
                for (size_t i = 0; i <= n; ++i)
                    weva_element_set_attribute(fresh, weva_document_query(fresh, steps[i].target), "style", steps[i].style);
                CHECK(weva_document_update(fresh, 0) == WEVA_OK);
                const std::string a = boxes(live), b = boxes(fresh);
                if (a != b) std::printf("  section{%s} .p{%s} step %zu:\n%sfresh:\n%s", layout, inner, n, a.c_str(), b.c_str());
                CHECK(a == b);
                weva_document_destroy(fresh);
            }
            weva_document_destroy(live);
        }
    }
}

// The 2x2 picture in a 100x60 box, where Chrome puts it: its position and size,
// and the width of the box.
void test_replaced_img_bounds() {
    weva::ImageStore store = quad_store();
    struct Row { const char* name; const char* css; double x, y, w, h, parent; };
    const Row rows[] = {
        {"max width", "img{max-width:1px}", 0, 0, 1, 1, 100},
        {"percent max width", "section{width:1px}img{max-width:100%}", 0, 0, 1, 1, 1},
        {"max height", "img{max-height:1px}", 0, 0, 1, 1, 100},
        {"min width", "img{min-width:30px}", 0, 0, 30, 30, 100},
        {"min height", "img{min-height:30px}", 0, 0, 30, 30, 100},
        {"min width over max height", "img{min-width:10px;max-height:5px}", 0, 0, 10, 5, 100},
        {"both maximums", "img{max-width:1px;max-height:.5px}", 0, 0, 0.5, 0.5, 100},
        {"both minimums", "img{min-width:10px;min-height:20px}", 0, 0, 20, 20, 100},
        {"minimum beats maximum", "img{min-width:20px;max-width:10px}", 0, 0, 20, 20, 100},
        {"width, max height", "img{width:40px;max-height:10px}", 0, 0, 40, 10, 100},
        {"height, max width", "img{height:30px;max-width:10px}", 0, 0, 10, 30, 100},
        {"height, min width", "img{height:10px;min-width:20px}", 0, 0, 20, 10, 100},
        {"percent max height", "img{width:80px;max-height:50%}", 0, 0, 80, 30, 100},
        {"calc width", "img{width:calc(100% - 60px)}", 0, 0, 40, 40, 100},
        {"border box", "img{box-sizing:border-box;padding:5px;max-width:20px;min-height:40px}", 0, 0, 20, 40, 100},
        {"content box", "img{padding:5px;min-width:20px}", 0, 0, 30, 30, 100},
        {"ratio", "img{width:40px;aspect-ratio:2}", 0, 0, 40, 20, 100},
        {"ratio alone", "img{aspect-ratio:2}", 0, 0, 2, 1, 100},
        {"ratio from height", "img{height:10px;aspect-ratio:2}", 0, 0, 20, 10, 100},
        {"auto ratio", "img{width:40px;aspect-ratio:auto 2}", 0, 0, 40, 40, 100},
        {"inline", "img{display:inline;vertical-align:top;max-width:1px}", 0, 0, 1, 1, 100},
        {"inline percent", "section{width:20px}img{display:inline;vertical-align:top;height:40px;max-width:100%}", 0, 0, 20, 40, 20},
        {"float", "img{float:right;min-width:20px}", 80, 0, 20, 20, 100},
        {"centred", "img{margin:0 auto;height:20px}", 40, 0, 20, 20, 100},
        {"centred, too wide", "section{width:10px}img{margin:0 auto;height:20px}", 0, 0, 20, 20, 10},
        {"one auto margin", "img{margin-left:auto;height:20px}", 80, 0, 20, 20, 100},
        {"absolute height", "img{position:absolute;height:30px}", 0, 0, 30, 30, 100},
        {"absolute percent height", "img{position:absolute;top:0;left:0;height:50%}", 0, 0, 30, 30, 100},
        {"pinned and centred", "img{position:absolute;inset:0;margin:auto;width:20px}", 40, 20, 20, 20, 100},
        {"pinned, own size, centred", "img{position:absolute;inset:0;margin:auto}", 49, 29, 2, 2, 100},
        {"pinned and centred across", "img{position:absolute;inset:0;margin:0 auto;height:20px}", 40, 0, 20, 20, 100},
        {"pinned and centred, minimum", "img{position:absolute;inset:0;margin:auto;min-width:20px;max-height:50%}", 40, 20, 20, 20, 100},
        {"absolute percent maximum", "img{position:absolute;top:0;left:0;width:auto;min-width:80px;max-height:50%}", 0, 0, 80, 30, 100},
        {"absolute max height", "section{height:1px}img{position:absolute;max-height:100%}", 0, 0, 1, 1, 100},
        {"pinned and centred, maximums", "img{position:absolute;inset:0;margin:auto;min-height:100px;max-width:100%;max-height:100%}", 0, -20, 100, 100, 100},
        {"row, max height", "section{display:flex;align-items:start}img{height:40px;max-height:10px}", 0, 0, 10, 10, 100},
        {"row, max height of the picture", "section{display:flex;align-items:start}img{max-height:1px}", 0, 0, 1, 1, 100},
        {"row, stretched", "section{display:flex}", 0, 0, 60, 60, 100},
        {"row, max width", "section{display:flex;align-items:start}img{height:50px;max-width:20px}", 0, 0, 20, 50, 100},
        {"row, shrunk", "section{display:flex;align-items:start;width:20px}img{width:40px;min-width:0;max-height:15px}", 0, 0, 20, 15, 20},
        {"column, max height", "section{display:flex;flex-direction:column;align-items:start}img{max-height:1px}", 0, 0, 1, 1, 100},
        {"column, percent", "section{display:flex;flex-direction:column;align-items:center;width:1px}img{max-width:100%}", 0, 0, 1, 1, 1},
        {"grid, centred", "section{display:grid;place-items:center}img{min-width:20px}", 40, 20, 20, 20, 100},
        {"grid, max height", "section{display:grid;justify-items:start;align-items:start}img{max-height:1px}", 0, 0, 1, 1, 100},
        {"fitted parent", "section{width:max-content;height:auto}img{min-height:30px}", 0, 0, 30, 30, 30},
        {"fitted parent, max height", "section{width:max-content;height:auto}img{max-height:1px}", 0, 0, 1, 1, 1},
        {"fitted parent, wide", "section{float:left;width:auto;height:auto}img{height:30px;max-width:50%}", 0, 0, 15, 30, 30},
        {"row, stretched, padding", "section{display:flex}img{padding:5px;margin:4px}", 4, 4, 52, 52, 100},
        {"row, stretched, bounded", "section{display:flex}img{max-height:20px}", 0, 0, 20, 20, 100},
        {"row, stretched, max width", "section{display:flex}img{max-width:20px}", 0, 0, 20, 60, 100},
        {"row, stretched, shrunk", "section{display:flex;width:30px}", 0, 0, 60, 60, 30},
        {"row, stretched, shrinks", "section{display:flex;width:30px}img{min-width:0}", 0, 0, 30, 60, 30},
        {"row, stretched, own width", "section{display:flex}img{width:10px}", 0, 0, 10, 60, 100},
        {"row, stretched, auto height", "section{display:flex;height:auto}img{min-width:7px}", 0, 0, 7, 7, 100},
        {"row, stretched, wraps", "section{display:flex;flex-wrap:wrap}", 0, 0, 2, 60, 100},
        {"row, stretched, ratio", "section{display:flex}img{aspect-ratio:2;min-width:0}", 0, 0, 100, 60, 100},
        {"row, grows", "section{display:flex}img{flex:1}", 0, 0, 100, 60, 100},
        {"column, stretched", "section{display:flex;flex-direction:column}", 0, 0, 100, 100, 100},
        {"column, stretched, padding", "section{display:flex;flex-direction:column}img{padding:5px;margin:4px}", 4, 4, 92, 92, 100},
        {"column, stretched, auto height", "section{display:flex;flex-direction:column;height:auto}", 0, 0, 100, 100, 100},
        {"column, stretched, bounded", "section{display:flex;flex-direction:column}img{max-width:20px}", 0, 0, 20, 20, 100},
        {"column, stretched, minimum", "section{display:flex;flex-direction:column}img{min-height:0}", 0, 0, 100, 60, 100},
        {"column, stretched, own height", "section{display:flex;flex-direction:column}img{height:10px}", 0, 0, 100, 10, 100},
        {"grid, stretched", "section{display:grid}", 0, 0, 2, 2, 100},
        {"grid, stretched, one axis", "section{display:grid}img{justify-self:stretch}", 0, 0, 100, 100, 100},
        // Not what Chrome does, which keeps 2x2 and 30x30: pages rely on it.
        {"pinned", "img{position:absolute;inset:0}", 0, 0, 100, 60, 100},
        {"pinned height", "img{position:absolute;inset:0;height:30px}", 0, 0, 100, 30, 100},
    };
    for (const Row& row : rows) {
        Fixture f;
        f.ctx.images = &store;
        CHECK(f.css(std::string("html,body{margin:0}section{display:block;position:relative;width:100px;height:60px}"
                                "img{display:block}") + row.css));
        CHECK(f.layout("<body><section id=box><img id=a src='quad.png'></section></body>", 400, 300));
        const Box& b = f.tree[f.find("a")];
        double x = 0, y = 0;
        for (BoxId i = f.find("a"); i != kNoBox; i = f.tree[i].parent) { x += f.tree[i].x; y += f.tree[i].y; }
        const double parent = f.tree[f.find("box")].width;
        const auto same = [](double a, double b) { return std::fabs(a - b) < 0.02; };
        const bool ok = same(x, row.x) && same(y, row.y) && same(b.width, row.w) && same(b.height, row.h) &&
                        same(parent, row.parent);
        if (!ok) std::printf("  %s: %g,%g %gx%g in %g, Chrome %g,%g %gx%g in %g\n", row.name, x, y, b.width,
                             b.height, parent, row.x, row.y, row.w, row.h, row.parent);
        CHECK(ok);
    }
}


// ---- border-image -------------------------------------------------------
//
// A 9x9 source with a different colour in each of its nine 3x3 blocks, so a
// piece drawn from the wrong slice names itself instead of merely looking
// odd. Sliced 3, every piece is one block.
const uint8_t k_nine_png[] = {
    137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82,
    0, 0, 0, 9, 0, 0, 0, 9, 8, 6, 0, 0, 0, 224, 145, 6,
    16, 0, 0, 0, 51, 73, 68, 65, 84, 120, 156, 173, 202, 49, 1, 0,
    48, 8, 3, 193, 23, 134, 48, 36, 226, 138, 178, 164, 32, 32, 195, 45,
    201, 83, 208, 66, 29, 212, 50, 70, 51, 124, 51, 200, 28, 151, 43, 202,
    160, 37, 114, 17, 185, 108, 209, 3, 158, 234, 162, 244, 35, 248, 215, 209,
    0, 0, 0, 0, 73, 69, 78, 68, 174, 66, 96, 130,
};

namespace {

weva::DecodedImage nine() { return weva::decode_png(k_nine_png, sizeof(k_nine_png)); }

// The colour at a texel of a rasterized border image.
struct Px { int r, g, b, a; };
Px at(const std::vector<uint8_t>& rgba, int w, int x, int y) {
    const size_t o = (static_cast<size_t>(y) * w + x) * 4;
    return {rgba[o], rgba[o + 1], rgba[o + 2], rgba[o + 3]};
}
bool is(const Px& p, int r, int g, int b) {
    return p.a == 255 && p.r == r && p.g == g && p.b == b;
}

} // namespace

void test_border_image() {
    const weva::DecodedImage image = nine();
    CHECK(image.valid());
    CHECK(image.width == 9 && image.height == 9);
    if (!image.valid()) return;

    // The nine pieces, into a 60x40 box with 12px borders. Each corner must
    // carry its own block's colour, each edge the block between them, and the
    // centre nothing at all without `fill`.
    BorderImage bi;
    bi.image = &image;
    bi.slice = {3, 3, 3, 3, false};
    bi.width = {12, 12, 12, 12};
    std::vector<uint8_t> rgba;
    rasterize_border_image(bi, 60, 40, 60, 40, &rgba);

    CHECK(is(at(rgba, 60, 5, 5), 200, 0, 0));       // top-left
    CHECK(is(at(rgba, 60, 30, 5), 0, 200, 0));      // top edge
    CHECK(is(at(rgba, 60, 54, 5), 0, 0, 200));      // top-right
    CHECK(is(at(rgba, 60, 5, 20), 200, 200, 0));    // left edge
    CHECK(is(at(rgba, 60, 54, 20), 0, 200, 200));   // right edge
    CHECK(is(at(rgba, 60, 5, 35), 120, 60, 0));     // bottom-left
    CHECK(is(at(rgba, 60, 30, 35), 60, 120, 0));    // bottom edge
    CHECK(is(at(rgba, 60, 54, 35), 0, 60, 120));    // bottom-right

    // The middle is left alone: a frame sits OVER whatever the box already
    // has, which is the whole point of not filling by default.
    CHECK(at(rgba, 60, 30, 20).a == 0);

    // With `fill`, the centre block is painted.
    bi.slice.fill = true;
    rasterize_border_image(bi, 60, 40, 60, 40, &rgba);
    CHECK(is(at(rgba, 60, 30, 20), 200, 0, 200));   // the centre block

    // A slice bigger than the source is clamped so opposing pairs cannot
    // overlap -- otherwise the two corners would read past each other.
    BorderImage big = bi;
    big.slice = {90, 90, 90, 90, false};
    rasterize_border_image(big, 60, 40, 60, 40, &rgba);
    CHECK(is(at(rgba, 60, 5, 5), 200, 0, 0));       // still the top-left block

    // Widths that would overlap are clamped the same way, and the result must
    // still be drawn rather than abandoned.
    BorderImage fat = bi;
    fat.width = {100, 100, 100, 100};
    rasterize_border_image(fat, 60, 40, 60, 40, &rgba);
    CHECK(at(rgba, 60, 5, 5).a == 255);

    // A repeating edge tiles the source at its natural size instead of
    // stretching it, so the same colour recurs along the run.
    BorderImage tiled = bi;
    tiled.repeat_x = BorderImageRepeat::Repeat;
    rasterize_border_image(tiled, 60, 40, 60, 40, &rgba);
    CHECK(is(at(rgba, 60, 30, 5), 0, 200, 0));      // the top edge is still its block

    // The tile is scaled to the border first: these 3 texels are 12 pixels
    // here, one copy sits in the middle of the run, and `space` leaves gaps.
    BorderImage spaced = bi;
    spaced.slice.fill = false;
    spaced.repeat_x = BorderImageRepeat::Space;
    rasterize_border_image(spaced, 64, 40, 64, 40, &rgba);   // 40px run: 3 tiles, 4 gaps of 1px
    CHECK(at(rgba, 64, 12, 5).a == 0 && at(rgba, 64, 13, 5).a == 255 && at(rgba, 64, 24, 5).a == 255);
    CHECK(at(rgba, 64, 25, 5).a == 0 && at(rgba, 64, 26, 5).a == 255 && at(rgba, 64, 51, 5).a == 0);
    rasterize_border_image(spaced, 34, 40, 34, 40, &rgba);   // no room for one
    CHECK(at(rgba, 34, 17, 5).a == 0 && at(rgba, 34, 5, 5).a == 255);

    // Nothing to draw is not a crash.
    BorderImage empty;
    rasterize_border_image(empty, 60, 40, 60, 40, &rgba);
    CHECK(rgba.size() == 60u * 40u * 4u);
    bool all_clear = true;
    for (uint8_t v : rgba) all_clear = all_clear && v == 0;
    CHECK(all_clear);
}

void test_background_shorthand() {
    {
        std::vector<ShorthandLonghand> out;
        CHECK(expand_shorthand("background", "linear-gradient(180deg, #000 0%, #fff 100%)", &out));
        CHECK(longhand(out, "background-image") == "linear-gradient(180deg, #000 0%, #fff 100%)");
        CHECK(longhand(out, "background-color") == "transparent");
        CHECK(longhand(out, "background-repeat") == "repeat");
        CHECK(longhand(out, "background-size") == "auto");
        CHECK(longhand(out, "background-position") == "0% 0%");
    }
    {
        std::vector<ShorthandLonghand> out;
        CHECK(expand_shorthand("background", "#123456 url(x.png) no-repeat center / cover", &out));
        CHECK(longhand(out, "background-color") == "#123456");
        CHECK(longhand(out, "background-image") == "url(x.png)");
        CHECK(longhand(out, "background-repeat") == "no-repeat");
        CHECK(longhand(out, "background-position") == "center");
        CHECK(longhand(out, "background-size") == "cover");
    }
    {
        // A bare colour: the image resets to none, which is what lets a rule
        // override an earlier gradient.
        std::vector<ShorthandLonghand> out;
        CHECK(expand_shorthand("background", "rgba(255, 255, 255, 0.04)", &out));
        CHECK(longhand(out, "background-color") == "rgba(255, 255, 255, 0.04)");
        CHECK(longhand(out, "background-image") == "none");
    }
    {
        // Two layers: two images, one colour, per-layer lists.
        std::vector<ShorthandLonghand> out;
        CHECK(expand_shorthand("background",
                               "radial-gradient(circle at 50% 35%, red, transparent 60%), "
                               "linear-gradient(180deg, #2a1c52 0%, #110a23 100%) #000",
                               &out));
        CHECK(longhand(out, "background-image") ==
              "radial-gradient(circle at 50% 35%, red, transparent 60%), "
              "linear-gradient(180deg, #2a1c52 0%, #110a23 100%)");
        CHECK(longhand(out, "background-color") == "#000");
        CHECK(longhand(out, "background-repeat") == "repeat, repeat");
    }
}

void test_gradient_parsing() {
    const LinearColor black = LinearColor::black();
    {
        Gradient g;
        CHECK(parse_gradient("linear-gradient(to right, red, blue)", black, &g));
        CHECK(g.kind == Gradient::Kind::Linear);
        CHECK(near(g.angle_deg, 90));
        CHECK(g.stops.size() == 2);
        CHECK(!g.stops[0].has_position && !g.stops[1].has_position);
    }
    {
        Gradient g;
        CHECK(parse_gradient("linear-gradient(45deg, #000 10%, #fff 90%)", black, &g));
        CHECK(near(g.angle_deg, 45));
        CHECK(near(g.stops[0].position, 0.1) && near(g.stops[1].position, 0.9));
    }
    {
        Gradient g;
        CHECK(parse_gradient("linear-gradient(to top right, red, blue)", black, &g));
        CHECK(g.corner == (2 | 4));
    }
    {
        Gradient g;
        CHECK(parse_gradient("radial-gradient(circle at 50% 35%, rgba(179, 136, 255, 0.35), transparent 60%)",
                             black, &g));
        CHECK(g.kind == Gradient::Kind::Radial);
        CHECK(g.circle);
        CHECK(g.pos_x_raw == "50%" && g.pos_y_raw == "35%");
        CHECK(g.stops.size() == 2 && near(g.stops[1].position, 0.6));
        CHECK(near(g.stops[1].color.a, 0));
    }
    {
        Gradient g;
        CHECK(parse_gradient("conic-gradient(from 90deg at 25% 75%, red, blue)", black, &g));
        CHECK(g.kind == Gradient::Kind::Conic);
        CHECK(near(g.from_deg, 90));
        CHECK(g.pos_x_raw == "25%" && g.pos_y_raw == "75%");
    }
    {
        // A colour hint between two stops, a double-position stop, and the
        // repeating form.
        Gradient g;
        CHECK(parse_gradient("repeating-linear-gradient(90deg, red 0px, 30%, blue 10px 20px)", black, &g));
        CHECK(g.repeating);
        CHECK(g.stops.size() == 4);
        CHECK(g.stops[1].is_hint);
        CHECK(g.stops[2].is_px && near(g.stops[2].position, 10));
        CHECK(near(g.stops[3].position, 20));
    }
    {
        Gradient g;
        CHECK(!parse_gradient("url(x.png)", black, &g));
        CHECK(!parse_gradient("linear-gradient(red)", black, &g));
    }
}

// A calc() stop position: `calc(72 * 1%)` is the 72% mark (the ring idiom).
void test_gradient_calc_stop_position() {
    Gradient g;
    CHECK(parse_gradient("conic-gradient(rgb(0, 0, 255) calc(72 * 1%), rgba(255, 255, 255, 0.08) 0)", LinearColor::white(), &g));
    CHECK(g.stops.size() == 2);
    CHECK(g.stops[0].has_position && !g.stops[0].is_px && std::fabs(g.stops[0].position - 0.72) < 1e-9);
    Gradient h;
    CHECK(parse_gradient("linear-gradient(red calc(10px + 5px), blue)", LinearColor::white(), &h));
    // A length resolves with the box: red up to 15px, then a ramp.
    CHECK(h.stops[0].has_position && h.stops[0].is_px);
    float at[4];
    sample_gradient(h, 0, 14.9, 10, 115, LayoutContext{}, 16, at);
    CHECK(at[0] == 1 && at[2] == 0);
    sample_gradient(h, 0, 65, 10, 115, LayoutContext{}, 16, at);
    CHECK(near(at[0], .5, 1e-3) && near(at[2], .5, 1e-3));
}

// Compare prepared interpolation against the original scalar arithmetic,
// including hint indices, transparent endpoints and repeated stop ranges.
void test_gradient_prepared_color_spans() {
    const char* cases[] = {
        "linear-gradient(90deg, rgba(17, 109, 213, .37) 0%, rgba(229, 71, 43, .83) 100%)",
        "linear-gradient(90deg, rgba(17, 109, 213, .37) 0%, transparent 100%)",
        "linear-gradient(90deg, transparent 0%, rgba(229, 71, 43, .83) 100%)",
        "linear-gradient(90deg, rgba(17, 109, 213, .000001) 0%, rgba(229, 71, 43, .000003) 100%)",
        "linear-gradient(90deg, rgba(17, 109, 213, .37) 0%, rgba(17, 109, 213, .37) 100%)",
        "linear-gradient(90deg, rgba(17, 109, 213, .37) 0%, 25%, rgba(17, 109, 213, .37) 100%)",
        "linear-gradient(90deg, rgba(17, 109, 213, .37) 0%, 25%, rgba(229, 71, 43, .83) 100%)",
        "linear-gradient(90deg, red 0%, rgba(17, 109, 213, .37) 50%, blue 100%)",
        "repeating-linear-gradient(90deg, rgba(17, 109, 213, .37) 0%, rgba(229, 71, 43, .83) 50%)",
        "repeating-linear-gradient(90deg, rgba(255,255,255,.025) 0% 25%, transparent 25% 50%)"
    };
    LayoutContext ctx;
    for (const char* css : cases) {
        Gradient gradient;
        CHECK(parse_gradient(css, LinearColor::black(), &gradient));
        std::vector<std::array<float, 4>> colors;
        for (const auto& stop : gradient.stops) {
            Gradient constant;
            constant.stops = {stop};
            std::array<float, 4> color;
            sample_gradient(constant, 0, 0, 1, 1, ctx, 16, color.data());
            colors.push_back(color);
        }
        for (int point = -128; point <= 384; ++point) {
            const double x = point / 256.0;
            double t = x; // A 1x1, 90-degree gradient at y=.5 has t=x.
            const double last = gradient.stops.back().position;
            if (gradient.repeating) t -= last * std::floor(t / last);
            std::array<float, 4> expected = colors.back();
            if (t <= 0) expected = colors.front();
            else if (t < last) {
                for (size_t i = 0; i + 1 < gradient.stops.size(); ++i) {
                    if (gradient.stops[i].is_hint) continue;
                    size_t next = i + 1;
                    const bool hint = gradient.stops[next].is_hint;
                    if (hint) ++next;
                    const double p0 = gradient.stops[i].position;
                    const double p1 = gradient.stops[next].position;
                    if (t < p0 || t > p1) continue;
                    double local = p1 > p0 ? (t - p0) * (1.0 / (p1 - p0)) : 0;
                    if (hint) {
                        const double h = (gradient.stops[i + 1].position - p0) / (p1 - p0);
                        local = std::pow(local, std::log(0.5) / std::log(h));
                    }
                    const float fraction = static_cast<float>(std::clamp(local, 0.0, 1.0));
                    const auto& a = colors[i];
                    const auto& b = colors[next];
                    const float alpha = a[3] + (b[3] - a[3]) * fraction;
                    expected[3] = alpha > 0 ? alpha : 0;
                    for (int channel = 0; channel < 3; ++channel) {
                        const float pa = a[channel] * a[3], pb = b[channel] * b[3];
                        expected[channel] = alpha > 0 ? (pa + (pb - pa) * fraction) / alpha : 0;
                    }
                    break;
                }
            }
            float actual[4];
            sample_gradient(gradient, x, 0.5, 1, 1, ctx, 16, actual);
            for (int channel = 0; channel < 4; ++channel) CHECK(actual[channel] == expected[channel]);
        }
    }
}

// An opaque background replaces its backdrop. Adding a transparent top layer
// forces general multilayer compositing without changing the expected pixels.
void test_opaque_gradient_raster_equivalence() {
    const char* cases[] = {
        "linear-gradient(165deg, #244963, #101f35)",
        "linear-gradient(90deg, red, blue)",
        "linear-gradient(180deg, #123, #abc)",
        "linear-gradient(27deg, red 20%, green 45%, blue 80%)",
        "radial-gradient(circle at 30% 60%, #fac, #123)",
        "radial-gradient(ellipse at center, red, blue)",
        "linear-gradient(165deg, red 0%, 25%, blue 100%)",
        "linear-gradient(165deg, red 40%, blue 40%)",
        "repeating-linear-gradient(27deg, red 0%, blue 25%)",
    };
    LayoutContext ctx;
    BackgroundLayer clear;
    clear.is_gradient = true;
    CHECK(parse_gradient("linear-gradient(transparent, transparent)", LinearColor::black(), &clear.gradient));
    for (const char* css : cases) {
        BackgroundLayer layer;
        layer.is_gradient = true;
        CHECK(parse_gradient(css, LinearColor::black(), &layer.gradient));
        for (const auto size : {std::array<int, 2>{17, 13}, {39, 51}, {390, 512}}) {
            std::vector<uint8_t> direct, composited;
            rasterize_background({layer}, LinearColor::white(), size[0], size[1],
                                 size[0], size[1], ctx, 16, &direct);
            rasterize_background({clear, layer}, LinearColor::white(), size[0], size[1],
                                 size[0], size[1], ctx, 16, &composited);
            CHECK(direct == composited);
        }
    }
}

// CSS Compositing 1 §9 background-blend-mode and CSS Masking 1 §6 mask-image
// in the rasterizer: a layer blends with what is under it; a mask layer's
// coverage multiplies the result; masks add; luminance reads brightness.
void test_background_blend_and_mask() {
    const LinearColor black = LinearColor::black();
    const LinearColor white = LinearColor::from_srgb(255, 255, 255, 1);
    const LinearColor red = LinearColor::from_srgb(255, 0, 0, 1);
    LayoutContext ctx;
    BackgroundLayer blue;
    CHECK(parse_gradient("linear-gradient(rgb(0, 0, 255), rgb(0, 0, 255))", black, &blue.gradient));
    blue.is_gradient = true;
    std::vector<uint8_t> rgba;
    const auto texel = [&](int i) { return std::array<int, 4>{rgba[i * 4], rgba[i * 4 + 1], rgba[i * 4 + 2], rgba[i * 4 + 3]}; };
    for (const auto& [mode, r, g, b] : std::vector<std::tuple<BlendMode, int, int, int>>{
             {BlendMode::Normal, 0, 0, 255},     {BlendMode::Multiply, 0, 0, 255},
             {BlendMode::Screen, 255, 255, 255}, {BlendMode::Difference, 255, 255, 0},
             {BlendMode::Darken, 0, 0, 255},     {BlendMode::Lighten, 255, 255, 255},
             {BlendMode::Exclusion, 255, 255, 0}}) {
        blue.blend = mode;
        rasterize_background({blue}, white, 10, 10, 1, 1, ctx, 16, &rgba);
        const auto t = texel(0);
        CHECK(t[0] == r && t[1] == g && t[2] == b && t[3] == 255);
    }
    // Over black, multiply is black and screen is the layer.
    blue.blend = BlendMode::Multiply;
    rasterize_background({blue}, black, 10, 10, 1, 1, ctx, 16, &rgba);
    CHECK(texel(0)[2] == 0);
    blue.blend = BlendMode::Screen;
    rasterize_background({blue}, black, 10, 10, 1, 1, ctx, 16, &rgba);
    CHECK(texel(0)[2] == 255 && texel(0)[0] == 0);

    // An alpha mask fading left to right over a red fill: the colour stays
    // red, the alpha follows the mask.
    BackgroundLayer mask;
    CHECK(parse_gradient("linear-gradient(to right, black, transparent)", black, &mask.gradient));
    mask.is_gradient = true;
    mask.is_mask = true;
    rasterize_background({mask}, red, 100, 10, 4, 1, ctx, 16, &rgba);
    CHECK(texel(0)[0] == 255 && texel(0)[1] == 0 && texel(0)[3] > 200);
    CHECK(texel(3)[3] < 60);
    CHECK(texel(1)[3] > texel(2)[3]);
    // A luminance mask: white keeps, black drops.
    BackgroundLayer lum;
    CHECK(parse_gradient("linear-gradient(to right, white, black)", black, &lum.gradient));
    lum.is_gradient = true;
    lum.is_mask = true;
    lum.mask_luminance = true;
    rasterize_background({lum}, red, 100, 10, 4, 1, ctx, 16, &rgba);
    CHECK(texel(0)[3] > 180 && texel(3)[3] < 40);
    // Two masks add: a left half and a right half together cover the row.
    BackgroundLayer left, right;
    CHECK(parse_gradient("linear-gradient(black, black)", black, &left.gradient));
    left.is_gradient = true; left.is_mask = true; left.size_x = "50%"; left.repeat_x = false;
    right = left;
    right.pos_x = "100%";
    rasterize_background({left}, red, 100, 10, 4, 1, ctx, 16, &rgba);
    CHECK(texel(0)[3] == 255 && texel(3)[3] == 0);
    rasterize_background({left, right}, red, 100, 10, 4, 1, ctx, 16, &rgba);
    CHECK(texel(0)[3] == 255 && texel(3)[3] == 255);
    // A mask layer is not a paint layer: under it the colour is untouched.
    rasterize_background({mask}, white, 100, 10, 4, 1, ctx, 16, &rgba);
    CHECK(texel(0)[0] == 255 && texel(0)[1] == 255 && texel(0)[2] == 255);

    // The properties reach the layers: blend per background layer, the mask
    // layers after them with their mode.
    Fixture f;
    CHECK(f.css("#a { width: 10px; height: 10px; background-color: #fff;"
                " background-image: linear-gradient(red, red), linear-gradient(blue, blue);"
                " background-blend-mode: multiply, screen;"
                " mask-image: linear-gradient(black, transparent), url(m.png); mask-mode: luminance, alpha;"
                " mask-size: 50% auto; mask-repeat: no-repeat }"));
    CHECK(f.layout("<body><div id=a></div></body>"));
    const std::vector<BackgroundLayer> layers =
        resolve_background_layers(f.tree[f.find("a")].style, LinearColor::black());
    CHECK(layers.size() == 4);
    CHECK(layers.size() == 4 && layers[0].blend == BlendMode::Multiply && layers[1].blend == BlendMode::Screen);
    CHECK(layers.size() == 4 && !layers[0].is_mask && layers[2].is_mask && layers[3].is_mask);
    CHECK(layers.size() == 4 && layers[2].mask_luminance && !layers[3].mask_luminance);
    CHECK(layers.size() == 4 && layers[2].size_x == "50%" && !layers[2].repeat_x && layers[3].url == "m.png");
}

// CSS Lists L3 §3.3 list-style-image: the marker is the image at its own
// size -- outside the content edge by default, in the flow for `inside` --
// followed by the marker gap; `none` and a missing image keep the bullet.
void test_list_style_image() {
    ImageStore store;
    store.set_reader([](const std::string& path, std::vector<uint8_t>* out) {
        if (path.find("missing") != std::string::npos) return false;
        out->assign(k_quad_png, k_quad_png + sizeof(k_quad_png));
        return true;
    });
    const DecodedImage* quad = store.get("quad.png");
    CHECK(quad && quad->width > 0 && quad->height > 0);
    Fixture f;
    f.ctx.images = &store;
    CHECK(f.css("html, body { margin: 0 } ul { margin: 0; padding-left: 40px; list-style-image: url(quad.png) }"
                "#n { list-style-image: none } #s { list-style: url(\"quad.png\") inside }"
                "#m { list-style-image: url(missing.png) }"));
    CHECK(f.layout("<body><ul><li id=a>item</li><li id=n>plain</li></ul>"
                   "<ul id=s><li id=b>in</li></ul><ul><li id=m>gone</li></ul></body>"));
    // The first line's boxes of a list item, in order.
    const auto line_boxes = [&](std::string_view id) {
        std::vector<BoxId> out;
        for (BoxId c : f.tree.children(f.find(id))) {
            if (f.tree[c].kind != BoxKind::Line) continue;
            for (BoxId r : f.tree.children(c)) out.push_back(r);
            break;
        }
        return out;
    };
    {
        const auto boxes = line_boxes("a");
        CHECK(boxes.size() >= 3);
        const Box& marker = f.tree[boxes[0]];
        CHECK(marker.kind == BoxKind::Block && !marker.list_marker_image.empty());
        CHECK(marker.width == quad->width && marker.height == quad->height);
        CHECK(marker.x < 0);   // outside: before the content edge
        CHECK(f.tree[boxes[1]].kind == BoxKind::Text && f.tree[boxes[1]].text == " ");
        CHECK(f.tree[boxes[2]].text == "item" && f.tree[boxes[2]].x == 0);
    }
    {
        const auto boxes = line_boxes("n");   // the longhand's `none` restores the bullet
        CHECK(!boxes.empty() && f.tree[boxes[0]].kind == BoxKind::Text && f.tree[boxes[0]].list_marker_image.empty());
    }
    {
        const auto boxes = line_boxes("b");   // inside: in the flow, the text after it
        CHECK(boxes.size() >= 3);
        const Box& marker = f.tree[boxes[0]];
        CHECK(marker.kind == BoxKind::Block && marker.x == 0);
        CHECK(f.tree[boxes[2]].x >= quad->width);
    }
    {
        const auto boxes = line_boxes("m");   // an image that fails to load: a bulletless 0-size atom is
        CHECK(!boxes.empty());                // still a marker box; the item's text stays at the edge
        CHECK(f.tree[boxes.back()].text == "gone" && f.tree[boxes.back()].x == 0);
    }
    // Painted: a textured draw the size of the marker, where the marker is.
    RecordingBackend backend;
    TextureCache cache;
    PaintContext paint;
    paint.backend = &backend;
    paint.images = &store;
    paint.texture_cache = &cache;
    cache.begin_pass();
    paint_tree(f.tree, f.root, f.ctx, paint);
    cache.end_pass(&backend);
    double ax = 0, ay = 0;
    absolute_position(f.tree, line_boxes("a")[0], &ax, &ay);
    bool drawn = false;
    for (const RecordingBackend::Draw& d : backend.draws) {
        if (d.texture == 0 || d.geometry.vertices.empty()) continue;
        const Rect r = bounds_of(d.geometry);
        if (near(r.x, ax, 0.01) && near(r.y, ay, 0.01) && near(r.width, quad->width, 0.01) && near(r.height, quad->height, 0.01)) drawn = true;
    }
    CHECK(drawn);
}

// CSS Backgrounds L3 §3.5 background-attachment: a fixed layer measures
// against the viewport and shows the box the part under it; a local layer
// moves with a scroll container's content.
void test_background_attachment() {
    const LinearColor black = LinearColor::black();
    LayoutContext ctx;
    BackgroundLayer ramp;
    CHECK(parse_gradient("linear-gradient(to right, rgb(0, 0, 0), rgb(255, 255, 255))", black, &ramp.gradient));
    ramp.is_gradient = true;
    ramp.repeat_x = ramp.repeat_y = false;
    std::vector<uint8_t> plain, shifted;
    // Over the box's own 100px: the first texel is dark, the last light.
    rasterize_background({ramp}, black, 100, 10, 4, 1, ctx, 16, &plain);
    CHECK(plain[0] < 60 && plain[12] > 190);
    // The same layer over a 400px viewport, the box 200px into it: the box
    // sees the middle of the ramp, brighter at its left than its own ramp's.
    ramp.attachment_fixed = true;
    ramp.area_w = 400;
    ramp.area_h = 10;
    ramp.shift_x = -200;
    rasterize_background({ramp}, black, 100, 10, 4, 1, ctx, 16, &shifted);
    CHECK(shifted[0] > 110 && shifted[0] < 150);   // x = 212.5 of 400
    CHECK(shifted[12] > shifted[0] && shifted[12] < 200);
    // The properties reach the layer, and the paint pass fills the area in:
    // a fixed layer on a box at x = 200 in a 400px viewport.
    Fixture f;
    CHECK(f.css("html, body { margin: 0 } #f { position: absolute; left: 200px; top: 0; width: 100px; height: 10px;"
                " background-image: linear-gradient(to right, rgb(0, 0, 0), rgb(255, 255, 255)); background-attachment: fixed }"
                "#s { position: absolute; left: 0; top: 0; width: 100px; height: 10px;"
                " background-image: linear-gradient(to right, rgb(0, 0, 0), rgb(255, 255, 255)); background-attachment: scroll, local }"));
    CHECK(f.layout("<body><div id=f></div><div id=s></div></body>", 400, 300));
    std::vector<BackgroundLayer> layers = resolve_background_layers(f.tree[f.find("f")].style, black);
    CHECK(layers.size() == 1 && layers[0].attachment_fixed && !layers[0].attachment_local);
    const std::vector<BackgroundLayer> two = resolve_background_layers(f.tree[f.find("s")].style, black);
    CHECK(two.size() == 1 && !two[0].attachment_fixed && !two[0].attachment_local);
    double fx = 0, fy = 0;
    absolute_position(f.tree, f.find("f"), &fx, &fy);
    apply_background_attachment(&layers, f.tree[f.find("f")], f.ctx, fx, fy);
    CHECK(layers[0].area_w == 400 && layers[0].area_h == 300 && layers[0].shift_x == -200 && layers[0].shift_y == 0);
    CHECK(!background_size_independent(layers));
    // Painted through the box path: the texture the fixed box draws with is
    // the ramp's middle, not its start.
    RecordingBackend backend;
    TextureCache cache;
    PaintContext paint;
    paint.backend = &backend;
    paint.texture_cache = &cache;
    cache.begin_pass();
    paint_tree(f.tree, f.root, f.ctx, paint);
    cache.end_pass(&backend);
    bool fixed_seen = false;
    for (const RecordingBackend::Draw& d : backend.draws) {
        if (d.texture == 0 || d.geometry.vertices.empty()) continue;
        const Rect r = bounds_of(d.geometry);
        if (!near(r.x, 200, 0.01)) continue;
        const auto it = backend.texture_bytes.find(d.texture);
        if (it == backend.texture_bytes.end() || it->second.empty()) continue;
        fixed_seen = it->second[0] > 90;   // a box-local ramp would start near black
    }
    CHECK(fixed_seen);
}

void test_paint_gradient_backgrounds_and_canvas() {
    // The body's gradient goes onto the canvas as one textured draw covering
    // the viewport (§14.2) and is not painted again on the body; a plain
    // `background:` colour reaches the box through the shorthand.
    Fixture f;
    CHECK(f.css("html, body { margin: 0; height: 100% }"
                "body { background: linear-gradient(180deg, #000, #fff) }"
                "#d { background: #f00; width: 100px; height: 50px }"
                "#g { background: radial-gradient(circle, red, blue); width: 40px; height: 40px;"
                "     border-radius: 8px }"));
    CHECK(f.layout("<body><div id=d></div><div id=g></div></body>"));
    RecordingBackend backend;
    std::vector<TextureHandle> owned;
    PaintContext paint;
    paint.backend = &backend;
    paint.owned_textures = &owned;
    paint_tree(f.tree, f.root, f.ctx, paint);

    int textured = 0, canvas = 0, red = 0;
    for (const RecordingBackend::Draw& d : backend.draws) {
        if (d.texture != 0) {
            ++textured;
            const Rect r = bounds_of(d.geometry);
            if (near(r.x, 0) && near(r.y, 0) && near(r.width, 1000) && near(r.height, 600)) ++canvas;
            continue;
        }
        if (!d.geometry.vertices.empty() && near(d.geometry.vertices[0].color.r, 1) &&
            near(d.geometry.vertices[0].color.g, 0)) {
            const Rect r = bounds_of(d.geometry);
            if (near(r.width, 100) && near(r.height, 50)) ++red;
        }
    }
    CHECK(textured == 2);
    CHECK(canvas == 1);
    CHECK(red == 1);
    CHECK(owned.size() == 2);
    CHECK(backend.textures.size() == 2);
    // A texel per pixel, up to the cap the layer's content earns. Both of
    // these gradients are smooth -- no conic, no repeated stop position -- so
    // both take the smooth cap, which the 1000x600 canvas hits and the 40x40
    // box is well under. See background_texture_side().
    bool has_canvas_tex = false, has_small_tex = false;
    for (const auto& kv : backend.textures) {
        if (kv.second.x == kSmoothGradientTexels && kv.second.y == kSmoothGradientTexels) {
            has_canvas_tex = true;
        }
        if (kv.second.x == 40 && kv.second.y == 40) has_small_tex = true;
    }
    CHECK(has_canvas_tex && has_small_tex);

    // And a gradient WITH a discontinuity keeps every texel it asks for: a
    // conic closes on itself, and smearing that seam is the one thing the cap
    // must not do.
    CHECK(f.css("html, body { margin: 0; height: 100% }"
                "body { background: conic-gradient(from 0deg, #000 0%, #fff 100%) }"));
    CHECK(f.layout("<body></body>"));
    RecordingBackend hard;
    std::vector<TextureHandle> hard_owned;
    PaintContext hard_paint;
    hard_paint.backend = &hard;
    hard_paint.owned_textures = &hard_owned;
    paint_tree(f.tree, f.root, f.ctx, hard_paint);
    bool full_size = false;
    for (const auto& kv : hard.textures) {
        if (kv.second.x == 1000 && kv.second.y == 600) full_size = true;
    }
    CHECK(full_size);
}

void test_blur_and_padded_rasterize() {
    // A lone opaque texel spreads over its neighbours and keeps its alpha
    // mass; the padded rasterizer leaves the pad transparent and masks the
    // rounded corners.
    std::vector<uint8_t> px(5 * 5 * 4, 0);
    px[(2 * 5 + 2) * 4 + 0] = 255;
    px[(2 * 5 + 2) * 4 + 3] = 255;
    blur_rgba(&px, 5, 5, 1.0);
    CHECK(px[(2 * 5 + 2) * 4 + 3] < 255);
    CHECK(px[(2 * 5 + 1) * 4 + 3] > 0);
    CHECK(px[(2 * 5 + 1) * 4 + 0] > 200);   // colour stays red, not darkened by transparency
    int mass = 0;
    for (int i = 0; i < 25; ++i) mass += px[i * 4 + 3];
    CHECK(mass > 200 && mass < 300);

    LayoutContext ctx;
    std::vector<uint8_t> tex;
    const BorderRadii round = BorderRadii::uniform(50);
    rasterize_background_padded({}, LinearColor::black(), 100, 100, 20, 20, 5, &round, ctx, 16, &tex);
    CHECK(tex.size() == 20 * 20 * 4);
    CHECK(tex[(0 * 20 + 0) * 4 + 3] == 0);          // in the pad
    CHECK(tex[(5 * 20 + 5) * 4 + 3] == 0);          // the box's corner, outside the circle
    CHECK(tex[(10 * 20 + 10) * 4 + 3] == 255);      // its centre

    // Square corners copy the original raster bytes into the padded image.
    // Check both representations of no radius, and a narrow, downscaled box.
    const BorderRadii square = BorderRadii::zero();
    const LinearColor color{0.17f, 0.43f, 0.91f, 0.37f};
    for (const BorderRadii* radii : {static_cast<const BorderRadii*>(nullptr), &square}) {
        std::vector<uint8_t> inner, padded;
        rasterize_background({}, color, 13, 71, 3, 17, ctx, 16, &inner);
        rasterize_background_padded({}, color, 13, 71, 7, 21, 2, radii, ctx, 16, &padded);
        std::vector<uint8_t> expected(7 * 21 * 4, 0);
        for (int y = 0; y < 17; ++y)
            for (int x = 0; x < 3; ++x)
                for (int c = 0; c < 4; ++c)
                    expected[((y + 2) * 7 + x + 2) * 4 + c] = inner[(y * 3 + x) * 4 + c];
        CHECK(padded == expected);
    }
}

// CSS Transforms 2 §8: the individual properties compose after the list --
// the list, then scale, rotate, translate -- about transform-origin.
void test_paint_individual_transform_properties() {
    Fixture f;
    CHECK(f.css("html, body { margin: 0 }"
                "#t { width: 100px; height: 50px; background: #0f0; translate: 50% 10px }"
                "#s { width: 100px; height: 50px; background: #00f; scale: 2 50%; transform-origin: 0 0 }"
                "#r { width: 100px; height: 50px; background: #f00; rotate: z 90deg }"
                "#c { width: 100px; height: 50px; background: #ff0; transform-origin: 0 0;"
                "     transform: translate(10px, 0); scale: 2; rotate: 90deg; translate: 5px 0 }"));
    CHECK(f.layout("<body><div id=t></div><div id=s></div><div id=r></div><div id=c></div></body>"));
    RecordingBackend backend;
    PaintContext paint;
    paint.backend = &backend;
    paint_tree(f.tree, f.root, f.ctx, paint);
    bool shifted = false, scaled = false, rotated = false, composed = false;
    for (const RecordingBackend::Draw& d : backend.draws) {
        if (d.geometry.vertices.empty()) continue;
        const Rect r = bounds_of(d.geometry);
        const LinearColor c = d.geometry.vertices[0].color;
        // translate: 50% of the width right, 10px down.
        if (near(c.g, 1) && near(c.r, 0) && near(c.b, 0) && near(r.x, 50, 1e-3) && near(r.y, 10, 1e-3)) shifted = true;
        // scale: 2 50% about the top-left corner: 200 wide, 25 tall, at y = 50.
        if (near(c.b, 1) && near(c.r, 0) && near(r.width, 200, 1e-3) && near(r.height, 25, 1e-3) &&
            near(r.x, 0, 1e-3) && near(r.y, 50, 1e-3)) scaled = true;
        // rotate: z 90deg about the centre (50, 125): a 50x100 mesh, y 75..175.
        if (near(c.r, 1) && near(c.g, 0) && near(r.width, 50, 1e-3) && near(r.height, 100, 1e-3) &&
            near(r.x, 25, 1e-3) && near(r.y, 75, 1e-3)) rotated = true;
        // composed, origin 0 0, box at y = 150: the list moves the box to
        // x 10..110, scale doubles it to 20..220 x 0..100 (local), rotate 90deg
        // maps (x, y) to (-y, x): x -100..0, y 20..220; translate 5px: x -95..-5.
        if (near(c.r, 1) && near(c.g, 1) && near(c.b, 0) && near(r.x, -95, 1e-3) && near(r.width, 100, 1e-3) &&
            near(r.y, 170, 1e-3) && near(r.height, 200, 1e-3)) composed = true;
    }
    CHECK(shifted);
    CHECK(scaled);
    CHECK(rotated);
    CHECK(composed);
    // A translated box is a containing block for its absolutely positioned
    // descendants, like a transformed one.
    Fixture g;
    CHECK(g.css("html, body { margin: 0 } #p { width: 200px; height: 100px; translate: 20px 0 }"
                "#a { position: absolute; left: 0; top: 0; width: 10px; height: 10px }"));
    CHECK(g.layout("<body><div id=p><div id=a></div></div></body>"));
    double ax = 0, ay = 0;
    absolute_position(g.tree, g.find("a"), &ax, &ay);
    CHECK(near(ax, 0) && near(ay, 0));   // its containing block is #p, not the viewport
}

// Runtime/Forms/InputRenderer.cs: the UA drawings on a control's box.
void test_paint_form_control_marks() {
    Fixture f;
    CHECK(f.css("html, body { margin: 0 }"
                "input { display: inline-block; width: 16px; height: 16px; padding: 0; border: 0 }"
                "#r { width: 100px; height: 18px; border: 1px solid #000 }"
                "select { display: inline-block; width: 100px; height: 30px; border: 0 }"
                "#a { accent-color: rgb(255, 0, 0) }"));
    CHECK(f.layout("<body><input id=c type=checkbox checked><input id=u type=checkbox>"
                   "<input id=a type=radio checked><input id=r type=range value=50>"
                   "<select id=s><option>A</option></select></body>"));
    RecordingBackend backend;
    PaintContext paint;
    paint.backend = &backend;
    paint_tree(f.tree, f.root, f.ctx, paint);

    int check = 0, tick = 0, red_dot = 0, thumb = 0, caret = 0;
    for (const RecordingBackend::Draw& d : backend.draws) {
        if (d.geometry.vertices.empty() || d.texture != 0) continue;
        // The marks are rounded, so they carry a coverage ramp; measure the
        // shape rather than the ramp, or every size below reads a pixel large.
        const Rect r = shape_bounds(d.geometry);
        const LinearColor c = d.geometry.vertices[0].color;
        // Sizes to a hundredth of a pixel, which is all shape_bounds can
        // recover through the arc approximation; the marks are all round.
        const double e = 0.01;
        // The checked box: the accent colour edge to edge, as Chrome fills it,
        // with the tick drawn over it in a contrasting colour.
        if (near(r.width, 16, e) && near(r.height, 16, e) && near(c.b, 0.671f)) ++check;
        // The tick itself: two angled strokes, lighter than the box under
        // them, and ONE draw -- both strokes go into the same mesh, or a
        // checkbox would cost two draws for the sake of a corner.
        if (r.width < 12 && r.height < 12 && c.r > 0.8f && c.g > 0.8f && c.b > 0.8f) ++tick;
        // radio dot in the author's accent colour: half the 16px box
        if (near(r.width, 8, e) && near(r.height, 8, e) && near(c.r, 1) && near(c.g, 0)) ++red_dot;
        // range thumb: content height 16 → a 14px knob
        if (near(r.width, 14, e) && near(r.height, 14, e)) ++thumb;
        // The select's arrow: a 9x5 triangle pointing down, in the control's
        // own text colour at three-quarter weight.
        if (near(r.width, 9, e) && near(r.height, 5, e) && c.a > 0.7f && c.a < 0.8f) ++caret;
    }
    CHECK(check == 1);     // the unchecked box draws no mark
    CHECK(tick == 1);      // both strokes, in one mesh
    CHECK(red_dot == 1);
    CHECK(thumb == 1);
    CHECK(caret == 1);
}

// clip-path and a rounded overflow:hidden cut the geometry, not just the
// scissor rectangle.
void test_paint_clip_path_and_rounded_overflow() {
    Fixture f;
    CHECK(f.css("html, body { margin: 0 }"
                "#t { width: 100px; height: 100px; background: #f00;"
                "     clip-path: polygon(0 0, 100% 0, 50% 100%) }"
                "#o { width: 100px; height: 100px; overflow: hidden; border-radius: 50px }"
                "#c { width: 100px; height: 100px; background: #00f }"
                "#s { width: 100px; height: 100px; overflow: hidden }"
                "#d { width: 100px; height: 100px; background: #0f0 }"));
    CHECK(f.layout("<body><div id=t></div><div id=o><div id=c></div></div>"
                   "<div id=s><div id=d></div></div></body>"));
    RecordingBackend backend;
    PaintContext paint;
    paint.backend = &backend;
    paint_tree(f.tree, f.root, f.ctx, paint);

    bool red = false, blue = false, green = false;
    for (const RecordingBackend::Draw& d : backend.draws) {
        if (d.geometry.vertices.empty()) continue;
        const LinearColor c = d.geometry.vertices[0].color;
        double area = 0;
        for (size_t i = 0; i + 2 < d.geometry.indices.size(); i += 3) {
            const auto& p = d.geometry.vertices[d.geometry.indices[i]].position;
            const auto& q = d.geometry.vertices[d.geometry.indices[i + 1]].position;
            const auto& r = d.geometry.vertices[d.geometry.indices[i + 2]].position;
            area += std::fabs((q.x - p.x) * (r.y - p.y) - (q.y - p.y) * (r.x - p.x)) * 0.5;
        }
        if (near(c.r, 1) && near(c.g, 0) && near(c.b, 0)) {
            red = true;
            CHECK(std::fabs(area - 5000) < 1e-3);   // the triangle is half the box
        } else if (near(c.b, 1) && near(c.r, 0)) {
            blue = true;
            // A circle of radius 50: pi * 2500, within the polygon approximation.
            CHECK(area < 7900 && area > 7700);
            for (const Vertex& v : d.geometry.vertices) {
                CHECK(!(near(v.position.x, 0) && near(v.position.y, 100)));   // no corner survives
            }
        } else if (near(c.g, 1) && near(c.r, 0)) {
            green = true;
            CHECK(std::fabs(area - 10000) < 1e-3);   // square overflow: untouched geometry
        }
    }
    CHECK(red && blue && green);

    // A polygon coordinate may be a calc() with spaces in it, in either
    // position of the pair. This one is a 2px diagonal band across a 100px
    // square: 396 square px. Cut at the calc()'s spaces, each pair was read
    // from its first two pieces and the shape was no longer that band.
    Fixture g;
    CHECK(g.css("html, body { margin: 0 }"
                "#l { width: 100px; height: 100px; background: #f00;"
                "     clip-path: polygon(0 0, 2px 0, 100% calc(100% - 2px), 100% 100%,"
                "                        calc(100% - 2px) 100%, 0 2px) }"));
    CHECK(g.layout("<body><div id=l></div></body>"));
    RecordingBackend band_backend;
    PaintContext band_paint;
    band_paint.backend = &band_backend;
    paint_tree(g.tree, g.root, g.ctx, band_paint);
    double band = 0;
    for (const RecordingBackend::Draw& d : band_backend.draws) {
        for (size_t i = 0; i + 2 < d.geometry.indices.size(); i += 3) {
            const auto& p = d.geometry.vertices[d.geometry.indices[i]].position;
            const auto& q = d.geometry.vertices[d.geometry.indices[i + 1]].position;
            const auto& r = d.geometry.vertices[d.geometry.indices[i + 2]].position;
            band += std::fabs((q.x - p.x) * (r.y - p.y) - (q.y - p.y) * (r.x - p.x)) * 0.5;
        }
    }
    CHECK(std::fabs(band - 396) < 1e-3);
}

// CSS Transforms 2 functions land on the plane instead of being dropped:
// translate3d moves, rotateX foreshortens, rotate3d about z is rotate,
// matrix3d keeps its affine part, and perspective()/translateZ do nothing.
void test_paint_transform_3d_projects_to_the_plane() {
    Fixture f;
    CHECK(f.css("div { width: 100px; height: 50px }"
                "#a { background: #f00; transform: translate3d(50%, 0, 10px) }"
                "#b { background: #0f0; transform: rotateX(60deg) }"
                "#c { background: #00f; transform: rotate3d(0, 0, 1, 90deg) }"
                "#d { background: #ff0; transform: matrix3d(1,0,0,0, 0,1,0,0, 0,0,1,0, 30,0,0,1) }"
                "#e { background: #0ff; transform: perspective(500px) translateZ(100px) scaleZ(3) }"
                "#g { background: #f0f; transform: rotateY(60deg) }"));
    CHECK(f.layout("<body><div id=a></div><div id=b></div><div id=c></div><div id=d></div>"
                   "<div id=e></div><div id=g></div></body>"));
    RecordingBackend backend;
    PaintContext paint;
    paint.backend = &backend;
    paint_tree(f.tree, f.root, f.ctx, paint);
    bool a = false, b = false, c = false, d = false, e = false, g = false;
    for (const RecordingBackend::Draw& dr : backend.draws) {
        if (dr.geometry.vertices.empty()) continue;
        const Rect r = bounds_of(dr.geometry);
        const LinearColor col = dr.geometry.vertices[0].color;
        const bool red = near(col.r, 1) && near(col.g, 0) && near(col.b, 0);
        const bool green = near(col.g, 1) && near(col.r, 0) && near(col.b, 0);
        const bool blue = near(col.b, 1) && near(col.r, 0) && near(col.g, 0);
        const bool yellow = near(col.r, 1) && near(col.g, 1) && near(col.b, 0);
        const bool cyan = near(col.g, 1) && near(col.b, 1) && near(col.r, 0);
        const bool magenta = near(col.r, 1) && near(col.b, 1) && near(col.g, 0);
        if (red && near(r.x, 50, 1e-3) && near(r.y, 0, 1e-3) && near(r.width, 100, 1e-3)) a = true;
        // cos 60deg = 0.5 about the centre: 25 tall, 12.5 down from the top.
        if (green && near(r.x, 0, 1e-3) && near(r.y, 50 + 12.5, 1e-3) && near(r.width, 100, 1e-3) &&
            near(r.height, 25, 1e-3)) b = true;
        if (blue && near(r.x, 25, 1e-3) && near(r.y, 100 - 25, 1e-3) && near(r.width, 50, 1e-3) &&
            near(r.height, 100, 1e-3)) c = true;
        if (yellow && near(r.x, 30, 1e-3) && near(r.y, 150, 1e-3) && near(r.width, 100, 1e-3)) d = true;
        if (cyan && near(r.x, 0, 1e-3) && near(r.y, 200, 1e-3) && near(r.width, 100, 1e-3) &&
            near(r.height, 50, 1e-3)) e = true;
        if (magenta && near(r.x, 25, 1e-3) && near(r.y, 250, 1e-3) && near(r.width, 50, 1e-3) &&
            near(r.height, 50, 1e-3)) g = true;
    }
    CHECK(a);
    CHECK(b);
    CHECK(c);
    CHECK(d);
    CHECK(e);
    CHECK(g);
}

// A transformed descendant is clipped where it lands on screen, not where
// it was laid out (level-select's rotated roads inside a round map).
void test_paint_clip_follows_descendant_transform() {
    Fixture f;
    CHECK(f.css("html, body { margin: 0 }"
                "#p { width: 100px; height: 100px; clip-path: circle(50px at 50px 50px) }"
                "#c { width: 100px; height: 100px; background: #00f; transform: translate(50px, 0) }"));
    CHECK(f.layout("<body><div id=p><div id=c></div></div></body>"));
    RecordingBackend backend;
    PaintContext paint;
    paint.backend = &backend;
    paint_tree(f.tree, f.root, f.ctx, paint);
    bool blue = false;
    for (const RecordingBackend::Draw& d : backend.draws) {
        if (d.geometry.vertices.empty()) continue;
        const LinearColor c = d.geometry.vertices[0].color;
        if (!(near(c.b, 1) && near(c.r, 0))) continue;
        blue = true;
        double area = 0;
        double minx = 1e9, maxx = -1e9;
        for (size_t i = 0; i + 2 < d.geometry.indices.size(); i += 3) {
            const auto& p = d.geometry.vertices[d.geometry.indices[i]].position;
            const auto& q = d.geometry.vertices[d.geometry.indices[i + 1]].position;
            const auto& r = d.geometry.vertices[d.geometry.indices[i + 2]].position;
            area += std::fabs((q.x - p.x) * (r.y - p.y) - (q.y - p.y) * (r.x - p.x)) * 0.5;
        }
        for (const Vertex& v : d.geometry.vertices) { minx = std::min<double>(minx, v.position.x); maxx = std::max<double>(maxx, v.position.x); }
        // The translated box covers x in [50, 150]; only the circle's right
        // half survives: pi * 50^2 / 2, and nothing left of x = 50.
        CHECK(area > 3750 && area < 4050);
        CHECK(minx > 49.9 && maxx < 100.1);
    }
    CHECK(blue);
}

// A colour glyph keeps its texels in the atlas and is drawn white.
namespace {
struct ColorStubFont : FontInterface {
    FaceHandle load_face(const std::vector<uint8_t>&, int) override { return FaceHandle{1}; }
    bool face_metrics(FaceHandle, double px, FaceMetrics* out) override {
        out->ascent = px * 0.8; out->descent = px * 0.2; out->units_per_em = px; return true;
    }
    bool glyph_index(FaceHandle, uint32_t cp, uint32_t* out) override { *out = cp; return true; }
    bool glyph_metrics(FaceHandle, uint32_t, double px, GlyphMetrics* out) override {
        out->advance = px; out->bearing_x = 0; out->bearing_y = px; out->width = 2; out->height = 2; return true;
    }
    bool rasterize(FaceHandle, uint32_t glyph, double, RenderMode, Bitmap* out) override {
        out->width = out->height = 2;
        out->data = {255, 255, 255, 255};
        if (glyph == 7) {
            out->is_color = true;
            out->rgba = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 10, 20, 30, 128};
        }
        return true;
    }
    void shape(FaceHandle, std::string_view utf8, double px, std::vector<ShapedGlyph>* out) override {
        out->clear();
        for (unsigned char c : utf8) { ShapedGlyph g; g.glyph = c; g.x_advance = px; out->push_back(g); }
    }
};
} // namespace

void test_color_glyphs() {
    ColorStubFont font;
    GlyphAtlas atlas(64, 64);
    const GlyphSlot* mono = atlas.get(&font, FaceHandle{1}, 65, 16);
    const GlyphSlot* color = atlas.get(&font, FaceHandle{1}, 7, 16);
    CHECK(mono && !mono->is_color);
    CHECK(color && color->is_color);
    RecordingBackend backend;
    const TextureHandle t = atlas.texture(&backend);
    const std::vector<uint8_t>& px = backend.texture_bytes[t.id];
    const auto at = [&](const GlyphSlot* s, int x, int y, int c) {
        return px[((static_cast<size_t>(s->y + y)) * 64 + s->x + x) * 4 + c];
    };
    CHECK(at(mono, 0, 0, 0) == 255 && at(mono, 0, 0, 3) == 255);
    CHECK(at(color, 0, 0, 0) == 255 && at(color, 0, 0, 1) == 0);      // red texel kept
    CHECK(at(color, 1, 1, 0) == 10 && at(color, 1, 1, 3) == 128);
    // Paint draws the colour glyph's quad white with the text's alpha, and a
    // coverage glyph in the text colour.
    PaintContext paint;
    paint.font = &font;
    paint.atlas = &atlas;
    paint.face = FaceHandle{1};
    Mesh mesh;
    const std::string text = std::string("A") + static_cast<char>(7);
    build_text_geometry(text, 0, 16, 16, LinearColor(1, 0, 0, 0.5f), paint, &mesh, 0, nullptr);
    CHECK(mesh.vertices.size() == 8);
    CHECK(near(mesh.vertices[0].color.r, 1) && near(mesh.vertices[0].color.g, 0));
    CHECK(near(mesh.vertices[4].color.r, 1) && near(mesh.vertices[4].color.g, 1) &&
          near(mesh.vertices[4].color.b, 1) && near(mesh.vertices[4].color.a, 0.5f));
}

// Filter Effects §8: brightness / grayscale rewrite the colours painted under
// the box; drop-shadow paints an outer shadow.
void test_paint_color_filters() {
    Fixture f;
    CHECK(f.css("html, body { margin: 0 }"
                "#dim { width: 40px; height: 40px; background: #ff0000; filter: brightness(0.5) }"
                "#grey { width: 40px; height: 40px; background: #ff0000; filter: grayscale(1) }"
                "#nest { filter: brightness(0.5) } #nest div { width: 40px; height: 40px;"
                "        background: #ffffff; filter: brightness(0.5) }"
                "#ds { width: 40px; height: 40px; background: #0000ff;"
                "      filter: drop-shadow(0 4px 6px rgba(0, 255, 0, 0.5)) }"));
    CHECK(f.layout("<body><div id=dim></div><div id=grey></div><div id=nest><div></div></div>"
                   "<div id=ds></div></body>"));
    RecordingBackend backend;
    PaintContext paint;
    paint.backend = &backend;
    paint_tree(f.tree, f.root, f.ctx, paint);
    int dim = 0, grey = 0, quarter = 0, green_shadow = 0;
    const auto s2l = [](float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); };
    const float half = s2l(0.5f);            // brightness(0.5) on #f00, in sRGB
    const float luma = s2l(0.2126f);         // grayscale(1) on #f00
    const float q = s2l(0.25f);              // two nested brightness(0.5)
    for (const RecordingBackend::Draw& d : backend.draws) {
        if (d.geometry.vertices.empty()) continue;
        const LinearColor c = d.geometry.vertices[0].color;
        if (std::fabs(c.r - half) < 0.01f && c.g == 0 && c.b == 0) ++dim;
        if (std::fabs(c.r - luma) < 0.01f && std::fabs(c.g - luma) < 0.01f && std::fabs(c.b - luma) < 0.01f) ++grey;
        if (std::fabs(c.r - q) < 0.01f && std::fabs(c.g - q) < 0.01f && std::fabs(c.b - q) < 0.01f) ++quarter;
        (void)c;
    }
    // The drop-shadow's colour used to ride on the vertices, one ring at a
    // time. It is a blurred texture now, so it is looked for where it went.
    for (const auto& kv : backend.texture_bytes) {
        const std::vector<uint8_t>& px = kv.second;
        for (size_t i = 0; i + 3 < px.size(); i += 4) {
            if (px[i + 3] == 0) continue;
            if (px[i] == 0 && px[i + 1] > 200 && px[i + 2] == 0) { ++green_shadow; break; }
        }
    }
    CHECK(dim == 1);
    CHECK(grey == 1);
    CHECK(quarter == 1);
    CHECK(green_shadow >= 1);
}

// A blurred box-shadow is ONE draw, and its falloff is a real Gaussian.
//
// It used to be a stack of up to 48 nested rings, and the test here counted
// them: enough steps that the banding did not show. There are no steps now --
// the shape is rasterized once, blurred, and drawn as a single textured quad --
// so what is checked is the property the ring count was standing in for. The
// alpha must fall away smoothly, through many distinct levels rather than a
// dozen, and it must be knocked out under the box, which is the one thing the
// ring path got for free by never drawing there.
void test_box_shadow_blur_falloff() {
    // The knockout rests on this, and a wrong answer here is silent -- the
    // shadow simply keeps its interior and washes across the box it belongs to.
    //
    // The last case is the one that actually went wrong. A radius LARGER than
    // the box is ordinary CSS (`border-radius: 999px` is how a pill is
    // written), and the corner test measures against an ellipse that big, so
    // the box's own centre reads as OUTSIDE it. Whoever calls this has to clamp
    // the radii to the box first, which is what the shadow now does.
    BorderRadii r20{};
    r20.top_left = r20.top_right = r20.bottom_right = r20.bottom_left = CornerRadius{20, 20};
    BorderRadii pill{};
    pill.top_left = pill.top_right = pill.bottom_right = pill.bottom_left = CornerRadius{999, 999};
    CHECK(near(rounded_rect_coverage(50, 20, 100, 40, nullptr), 1.0));
    CHECK(near(rounded_rect_coverage(50, 20, 100, 40, &r20), 1.0));
    CHECK(near(rounded_rect_coverage(-5, 20, 100, 40, nullptr), 0.0));
    CHECK(rounded_rect_coverage(50, 20, 100, 40, &pill) < 0.01);
    const BorderRadii clamped = clamp_radii_to_rect(pill, 100, 40);
    CHECK(near(rounded_rect_coverage(50, 20, 100, 40, &clamped), 1.0));

    Fixture f;
    CHECK(f.css("html, body { margin: 0 } #b { width: 100px; height: 40px; background: #fff;"
                " box-shadow: 0 8px 24px rgba(0, 0, 0, 0.5) }"));
    CHECK(f.layout("<body><div id=b></div></body>"));
    RecordingBackend backend;
    PaintContext paint;
    paint.backend = &backend;
    paint_tree(f.tree, f.root, f.ctx, paint);

    // One textured draw for the shadow, not a stack of translucent rings.
    int rings = 0;
    for (const RecordingBackend::Draw& d : backend.draws) {
        if (d.geometry.vertices.empty() || d.texture != 0) continue;
        const LinearColor c = d.geometry.vertices[0].color;
        if (c.r == 0 && c.g == 0 && c.b == 0 && c.a > 0 && c.a < 1) ++rings;
    }
    CHECK(rings == 0);

    // The shadow's texture: the one whose texels are black with a soft alpha.
    const std::vector<uint8_t>* shadow = nullptr;
    Vec2i size{0, 0};
    for (const auto& kv : backend.texture_bytes) {
        const std::vector<uint8_t>& px = kv.second;
        int soft = 0;
        for (size_t i = 0; i + 3 < px.size(); i += 4) {
            if (px[i] == 0 && px[i + 1] == 0 && px[i + 2] == 0 && px[i + 3] > 0 &&
                px[i + 3] < 255) {
                if (++soft > 64) break;
            }
        }
        if (soft > 64) {
            shadow = &px;
            size = backend.textures[kv.first];
        }
    }
    CHECK(shadow != nullptr);
    if (!shadow) return;

    // Down the middle: alpha rises into the shadow and is punched back to
    // nothing where the box sits over it.
    const int cx = size.x / 2;
    std::vector<int> column;
    for (int y = 0; y < size.y; ++y) {
        column.push_back((*shadow)[(static_cast<size_t>(y) * size.x + cx) * 4 + 3]);
    }
    int distinct = 0;
    for (size_t i = 1; i < column.size(); ++i) {
        if (column[i] != column[i - 1]) ++distinct;
    }
    // Twelve rings gave twelve steps down a column. A Gaussian gives a new
    // value at nearly every texel of its falloff.
    CHECK(distinct > 30);
    CHECK(column.front() == 0);          // outside the blur entirely
    CHECK(*std::max_element(column.begin(), column.end()) > 40);

    // The knockout: the box's own area takes none of the shadow. The box is
    // 100x40 and the shadow is offset 8px down, so a little above the middle
    // of the texture is inside it.
    const int knock_y = size.y / 2 - 4;
    if (knock_y > 0 && knock_y < size.y) {
        CHECK((*shadow)[(static_cast<size_t>(knock_y) * size.x + cx) * 4 + 3] == 0);
    }

    // The falloff is the one the spec names: a Gaussian of sigma = blur/2,
    // so the alpha outside a straight edge is A * 0.5 * erfc(d / (sigma * root
    // 2)). The ring path evaluated exactly that expression to pick each ring's
    // alpha; the texture has to land on the same curve, or the shadow is the
    // right shape and the wrong weight.
    {
        Fixture e;
        CHECK(e.css("html, body { margin: 0 } #b { width: 200px; height: 80px; background: #fff;"
                    " box-shadow: 0 0 20px rgba(0, 0, 0, 1) }"));
        CHECK(e.layout("<body><div id=b></div></body>"));
        RecordingBackend eb;
        PaintContext ep;
        ep.backend = &eb;
        paint_tree(e.tree, e.root, e.ctx, ep);
        const std::vector<uint8_t>* tex = nullptr;
        Vec2i tsize{0, 0};
        for (const auto& kv : eb.texture_bytes) {
            int soft = 0;
            for (size_t i = 3; i < kv.second.size(); i += 4) {
                if (kv.second[i] > 0 && kv.second[i] < 255 && ++soft > 64) break;
            }
            if (soft > 64) { tex = &kv.second; tsize = eb.textures[kv.first]; }
        }
        CHECK(tex != nullptr);
        if (tex) {
            const double sigma = 10.0;                  // blur 20 / 2
            const int pad = static_cast<int>(std::ceil(3 * sigma));
            const int cx = tsize.x / 2;
            // Straight down from the box's bottom edge, which sits `pad` texels
            // from the bottom of the texture.
            const int edge = tsize.y - pad;
            int worst = 0;
            for (int d = 2; d < static_cast<int>(3 * sigma) - 2; ++d) {
                const int y = edge + d;
                if (y < 0 || y >= tsize.y) break;
                const int got = (*tex)[(static_cast<size_t>(y) * tsize.x + cx) * 4 + 3];
                const double want =
                    255.0 * 0.5 * std::erfc(d / (sigma * 1.4142135623730951));
                const int err = static_cast<int>(std::fabs(got - want));
                if (err > worst) worst = err;
            }
            if (worst > 12) std::printf("  shadow falloff off by %d of 255\n", worst);
            CHECK(worst <= 12);
        }
    }

    // A spread with NO blur must still draw. That path keeps the ring, and it
    // regressed once: the layer loop evaluated edge coverage at exactly e == 0
    // and a strict `e < 0` test called it uncovered, so `0 0 0 20px` drew
    // nothing. Chrome renders a hard ring, 115/255 over white.
    Fixture g;
    CHECK(g.css("html, body { margin: 0 } #b { width: 100px; height: 40px; background: #fff;"
                " box-shadow: 0 0 0 20px rgba(0, 0, 0, 0.55) }"));
    CHECK(g.layout("<body><div id=b></div></body>"));
    RecordingBackend gb;
    PaintContext gp;
    gp.backend = &gb;
    paint_tree(g.tree, g.root, g.ctx, gp);
    int spread_only = 0;
    for (const RecordingBackend::Draw& d : gb.draws) {
        if (d.geometry.vertices.empty() || d.texture != 0) continue;
        const LinearColor c = d.geometry.vertices[0].color;
        if (c.r == 0 && c.g == 0 && c.b == 0 && c.a > 0 && c.a < 1) ++spread_only;
    }
    CHECK(spread_only >= 1);
}

void test_font_weight_resolution() {
    // CSS Fonts L4 §2.2: keywords and numbers; bolder / lighter against the
    // 400 base; italic and oblique both count as italic.
    Fixture f;
    CHECK(f.css("#a { font-weight: bold } #b { font-weight: 600 } #c { font-weight: lighter }"
                "#d { font-style: italic } #e { font-style: oblique 10deg } #n { }"));
    CHECK(f.layout("<body><p id=a></p><p id=b></p><p id=c></p><p id=d></p><p id=e></p><p id=n></p></body>"));
    const auto style = [&](std::string_view id) { return f.tree[f.find(id)].style; };
    CHECK(resolve_font_weight(style("a")) == 700);
    CHECK(resolve_font_weight(style("b")) == 600);
    CHECK(resolve_font_weight(style("c")) == 300);
    CHECK(resolve_font_weight(style("n")) == 400);
    CHECK(resolve_font_italic(style("d")));
    CHECK(resolve_font_italic(style("e")));
    CHECK(!resolve_font_italic(style("n")));
}

// background_size_independent() promises that two boxes of DIFFERENT sizes
// rasterize to identical texels at the same texture size. That promise is what
// lets the paint cache drop width and height from its key, so breaking it puts
// the wrong picture on screen -- and no page-comparison gate would notice,
// because the captured documents never resize.
//
// So it is checked directly: every answer is rasterized at several aspect
// ratios and the bytes compared. `true` must mean byte-identical. `false` is
// allowed to be conservative -- a gradient that happens not to move is still a
// correct thing to refuse to share -- so it is checked the other way only for
// the forms whose dependence is the reason the predicate exists.
void test_background_size_independence() {
    struct Case {
        const char* css;
        bool independent;
        bool must_differ;   // and, for the dependent ones, that it really does
    };
    const Case cases[] = {
        // Fully normalised: percentages all the way down, and an ELLIPSE, whose
        // two radii divide the two axes back out independently.
        {"radial-gradient(ellipse 80% 60% at 50% 0%, #16223a 0%, rgba(22,34,58,0) 55%)", true,
         false},
        {"radial-gradient(ellipse closest-side at 30% 70%, #fff, #000)", true, false},
        {"radial-gradient(ellipse farthest-corner at 50% 50%, #fff, #000)", true, false},
        // Axis-aligned linear: the ramp runs along one axis and normalises.
        {"linear-gradient(180deg, #0b0e16 0%, #080a10 100%)", true, false},
        {"linear-gradient(90deg, #f00 0%, #00f 100%)", true, false},
        {"linear-gradient(270deg, #f00 20%, #00f 80%)", true, false},

        // A px radius is an absolute distance; the box growing around it moves
        // the falloff.
        {"radial-gradient(ellipse 400px 300px at 50% 0%, #16223a 0%, rgba(22,34,58,0) 55%)", false,
         true},
        // One radius over two axes: the circle stays round while the box
        // stretches, so the normalised picture cannot.
        {"radial-gradient(circle closest-side at 50% 50%, #fff, #000)", false, true},
        // Off the axes, the iso-lines are only at that angle on a square box.
        {"linear-gradient(135deg, #36c2ff, #5b8cff)", false, true},
        // The magic corners put the same colours in the corners of any box, but
        // through an angle that depends on the box, so only to within rounding.
        {"linear-gradient(to bottom right, #36c2ff, #5b8cff)", false, false},
        // Angles around a centre distort with the aspect ratio.
        {"conic-gradient(from 0deg at 50% 50%, #f00, #0f0, #00f, #f00)", false, true},
        // A px stop sits a different fraction along the line on every width.
        {"linear-gradient(90deg, #36c2ff 0px, #5b8cff 300px)", false, true},
    };

    // Same texture size throughout -- that is the premise, and it is what the
    // cache key now pins instead of the box.
    const int tw = 128, th = 128;
    const double sizes[][2] = {{1280, 1135}, {1269, 1135}, {640, 1135}, {1280, 400}};

    for (const Case& c : cases) {
        LayoutContext ctx;
        ctx.viewport_width_px = 1280;
        ctx.viewport_height_px = 720;
        ComputedStyle style;
        style.set(CssPropertyRegistry::instance().id_of("background-image"), c.css);
        const LinearColor base{0, 0, 0, 0};
        const std::vector<BackgroundLayer> layers = resolve_background_layers(&style, base);
        CHECK(!layers.empty());
        CHECK(background_size_independent(layers) == c.independent);

        std::vector<uint8_t> first;
        rasterize_background(layers, base, sizes[0][0], sizes[0][1], tw, th, ctx, 16, &first);
        bool any_differed = false;
        for (size_t i = 1; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
            std::vector<uint8_t> other;
            rasterize_background(layers, base, sizes[i][0], sizes[i][1], tw, th, ctx, 16, &other);
            const bool same = other == first;
            if (!same) any_differed = true;
            // The whole promise, in one line: an independent answer means the
            // bytes match at every size, with no tolerance.
            if (c.independent) CHECK(same);
        }
        // And the dependent ones are not merely being refused out of caution.
        if (c.must_differ) CHECK(any_differed);
    }
}

// blur_flat_rgba() claims to produce what blur_rgba() would, for a buffer whose
// colour never varies. It is worth a test rather than an argument: the fast path
// skips three quarters of the filter on the grounds that those planes are the
// alpha plane times a constant, and if that reasoning is off by a rounding step
// every shadow in the engine shifts colour.
//
// Wherever there is any coverage at all, the two agree byte for byte. Where
// there is NONE they need not, and do not: the four-channel path divides the
// blurred colour by the blurred alpha, and at a texel whose alpha has fallen to
// a rounding residue that divide amplifies the residue into an arbitrary
// colour -- 204 of 255 away from the real one, in the case below. It is
// invisible directly, being fully transparent, but a straight-alpha texture is
// sampled bilinearly and those texels DO bleed into their neighbours, so
// carrying the actual colour there is the better of the two. That is what the
// fast path does, and it is the one place the outputs differ.
void test_blur_flat_matches_full() {
    struct Shape { int w, h; double sigma; };
    const Shape shapes[] = {
        {5, 5, 1.0}, {32, 32, 4.0}, {64, 24, 9.0}, {17, 61, 2.5}, {120, 90, 30.0},
    };
    // Colours chosen to land awkwardly: one that divides 255 evenly, one that
    // does not, one at full white and one nearly black.
    const uint8_t colours[][3] = {{51, 102, 153}, {200, 37, 91}, {255, 255, 255}, {1, 2, 3}};

    for (const Shape& s : shapes) {
        for (const auto& c : colours) {
            std::vector<uint8_t> full(static_cast<size_t>(s.w) * s.h * 4, 0);
            // A coverage field with an edge, a ramp and a hole in it, so the
            // blur has something to do in every direction.
            for (int y = 0; y < s.h; ++y) {
                for (int x = 0; x < s.w; ++x) {
                    const bool inside = x > s.w / 5 && x < s.w - s.w / 5 &&
                                        y > s.h / 5 && y < s.h - s.h / 5;
                    const bool hole = x > s.w / 2 && x < s.w / 2 + 3 && y > s.h / 2;
                    int a = 0;
                    if (inside && !hole) a = 40 + (x * 211 + y * 97) % 216;
                    if (a == 0) continue;
                    uint8_t* d = full.data() + (static_cast<size_t>(y) * s.w + x) * 4;
                    d[0] = c[0];
                    d[1] = c[1];
                    d[2] = c[2];
                    d[3] = static_cast<uint8_t>(a);
                }
            }
            std::vector<uint8_t> flat = full;
            blur_rgba(&full, s.w, s.h, s.sigma);
            blur_flat_rgba(&flat, s.w, s.h, s.sigma);

            // The alpha plane -- the whole picture, as far as a shadow is
            // concerned -- must be identical everywhere.
            for (size_t i = 3; i < full.size(); i += 4) CHECK(flat[i] == full[i]);
            // And so must the colour, wherever any of it shows.
            for (size_t i = 0; i < full.size(); i += 4) {
                if (full[i + 3] == 0) continue;
                CHECK(flat[i + 0] == full[i + 0]);
                CHECK(flat[i + 1] == full[i + 1]);
                CHECK(flat[i + 2] == full[i + 2]);
            }
        }
    }

    // The transparent texels really are the only difference, and the fast path
    // really does put the colour there -- stated as its own case so that a
    // future change making them agree everywhere is noticed rather than
    // silently accepted.
    {
        std::vector<uint8_t> full(17 * 61 * 4, 0);
        for (int y = 12; y < 49; ++y) {
            for (int x = 3; x < 14; ++x) {
                uint8_t* d = full.data() + (static_cast<size_t>(y) * 17 + x) * 4;
                d[0] = 51; d[1] = 102; d[2] = 153;
                d[3] = static_cast<uint8_t>(40 + (x * 211 + y * 97) % 216);
            }
        }
        std::vector<uint8_t> flat = full;
        blur_rgba(&full, 17, 61, 2.5);
        blur_flat_rgba(&flat, 17, 61, 2.5);
        CHECK(flat != full);
        int differing_with_coverage = 0, transparent_carrying_colour = 0;
        for (size_t i = 0; i < full.size(); i += 4) {
            const bool same = flat[i] == full[i] && flat[i + 1] == full[i + 1] &&
                              flat[i + 2] == full[i + 2];
            if (!same && full[i + 3] != 0) ++differing_with_coverage;
            if (!same && full[i + 3] == 0 && flat[i] == 51 && flat[i + 1] == 102 &&
                flat[i + 2] == 153) {
                ++transparent_carrying_colour;
            }
        }
        CHECK(differing_with_coverage == 0);
        CHECK(transparent_carrying_colour > 0);
    }

    // And the degenerate inputs the shadow paths really do hand it: a buffer
    // with no coverage anywhere, and a sigma below the threshold that makes
    // the whole call a no-op.
    std::vector<uint8_t> empty(64 * 4, 0);
    std::vector<uint8_t> empty_flat = empty;
    blur_rgba(&empty, 8, 8, 3.0);
    blur_flat_rgba(&empty_flat, 8, 8, 3.0);
    CHECK(empty_flat == empty);

    std::vector<uint8_t> tiny(64 * 4, 200);
    std::vector<uint8_t> tiny_flat = tiny;
    blur_rgba(&tiny, 8, 8, 0.1);
    blur_flat_rgba(&tiny_flat, 8, 8, 0.1);
    CHECK(tiny_flat == tiny);
}

namespace {
// Frozen scalar reference for the four-channel blur before strip/rounding
// optimization. Each channel is visited independently, with the original
// float differences, double accumulators, clamped edges and lround tail.
// Compare all bytes, including invisible RGB that bilinear sampling can use.
void scalar_blur(std::vector<uint8_t>* rgba, int w, int h, double sigma) {
    if (sigma <= 0.3 || w <= 0 || h <= 0) return;
    const size_t n = static_cast<size_t>(w) * h;
    std::vector<float> p(n * 4), tmp(n * 4);
    for (size_t i = 0; i < n; ++i) {
        const float a = (*rgba)[i * 4 + 3] / 255.0f;
        for (int c = 0; c < 3; ++c) p[i * 4 + c] = (*rgba)[i * 4 + c] / 255.0f * a;
        p[i * 4 + 3] = a;
    }
    const int r = std::max(1, static_cast<int>(std::sqrt(12.0 * sigma * sigma / 3.0 + 1.0))) / 2;
    const double inv = 1.0 / (2 * r + 1);
    for (int pass = 0; pass < 3; ++pass) {
        for (int c = 0; c < 4; ++c) {
            for (int y = 0; y < h; ++y) {
                const auto at = [&](int x) { return (static_cast<size_t>(y) * w + std::clamp(x, 0, w-1)) * 4 + c; };
                double acc = 0;
                for (int k = -r; k <= r; ++k) acc += p[at(k)];
                for (int x = 0; x < w; ++x) {
                    tmp[at(x)] = static_cast<float>(acc * inv);
                    acc += p[at(x+r+1)] - p[at(x-r)];
                }
            }
            for (int x = 0; x < w; ++x) {
                const auto at = [&](int y) { return (static_cast<size_t>(std::clamp(y, 0, h-1)) * w + x) * 4 + c; };
                double acc = 0;
                for (int k = -r; k <= r; ++k) acc += tmp[at(k)];
                for (int y = 0; y < h; ++y) {
                    p[at(y)] = static_cast<float>(acc * inv);
                    acc += tmp[at(y+r+1)] - tmp[at(y-r)];
                }
            }
        }
    }
    const auto byte = [](float v) {
        return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255));
    };
    for (size_t i = 0; i < n; ++i) {
        const float a = p[i * 4 + 3];
        for (int c = 0; c < 3; ++c) (*rgba)[i * 4 + c] = a > 0 ? byte(p[i * 4 + c] / a) : 0;
        (*rgba)[i * 4 + 3] = byte(a);
    }
}
}

void test_blur_matches_scalar() {
    for (const auto& size : {std::pair<int,int>{0,0}, {1,1}, {1,41}, {41,1}, {3,5},
                           {17,2}, {41,6}, {17,61}, {127,29}, {128,31}, {129,33},
                           {513,257}, {1024,656}, {1024,664}}) {
        const int w = size.first, h = size.second;
        for (double sigma : {0.0, 0.3, 0.31, 0.5, 1.0, 2.5, 30.0, 90.0}) {
            if (w > 500 && sigma != 2.5 && sigma != 30) continue;
            std::vector<uint8_t> input(static_cast<size_t>(w) * h * 4);
            uint32_t seed = 17;
            for (auto& v : input) { seed = 1664525u * seed + 1013904223u; v = seed >> 24; }
            auto flat = input;
            for (size_t i = 0; i < flat.size(); i += 4) {
                flat[i] = 200; flat[i + 1] = 37; flat[i + 2] = 91;
            }
            auto expected = input;
            scalar_blur(&expected, w, h, sigma);
            blur_rgba(&input, w, h, sigma);
            if (input != expected) std::printf("  blur bytes differ: %dx%d sigma=%g\n", w, h, sigma);
            CHECK(input == expected);
            // Interleaving rows in the one-channel shadow path must preserve
            // the scalar alpha, including 1/2/3-row tails and radii larger
            // than either dimension. The color remains the constant input.
            blur_flat_rgba(&flat, w, h, sigma);
            bool same_alpha = true, same_color = true;
            for (size_t i = 0; i < flat.size(); i += 4) {
                same_alpha &= flat[i + 3] == expected[i + 3];
                if (flat[i + 3] > 0)
                    same_color &= flat[i] == 200 && flat[i + 1] == 37 && flat[i + 2] == 91;
            }
            CHECK(same_alpha);
            CHECK(same_color);
        }
    }
}

void test_background_no_repeat_tile_edge_supersampled() {
    // A hard-edged gradient in a `no-repeat` tile that stops short of the box:
    // the adaptive sampler takes one sample where the layers are one straight
    // ramp and nine where a texel straddles an edge. The tile's OWN boundary is
    // such an edge, and here it falls mid-texel -- 10.5px across a 1px texel
    // grid -- so texel 10 must come out one-third covered, exactly as a full
    // 3x3 supersample says, rather than whatever its centre alone would say.
    LayoutContext ctx;
    ctx.viewport_width_px = 400;
    ctx.viewport_height_px = 300;
    BackgroundLayer layer;
    layer.is_gradient = true;
    CHECK(parse_gradient("linear-gradient(90deg, red 50%, blue 50%)", LinearColor::black(),
                         &layer.gradient));
    layer.size_x = "10.5px";
    layer.size_y = "20px";
    layer.repeat_x = layer.repeat_y = false;
    std::vector<uint8_t> rgba;
    rasterize_background({layer}, LinearColor{0, 0, 0, 0}, 20, 20, 20, 20, ctx, 16, &rgba);
    for (int y : {0, 9, 19}) {
        // Inside, away from both edges: one sample, the stop colour exactly.
        const Texel red = texel_at(rgba, 20, 2, y);
        CHECK(red.r == 255 && red.g == 0 && red.b == 0 && red.a == 255);
        // The stop at 5.25px: samples at 5 1/6 (red), 5 1/2 and 5 5/6 (blue).
        const Texel stop = texel_at(rgba, 20, 5, y);
        CHECK(stop.r == 85 && stop.g == 0 && stop.b == 170 && stop.a == 255);
        // The tile boundary: one column of three samples is inside it.
        const Texel boundary = texel_at(rgba, 20, 10, y);
        CHECK(boundary.a == 85 && boundary.b == 255 && boundary.r == 0);
        // Past the tile, nothing.
        CHECK(texel_at(rgba, 20, 11, y).a == 0);
        CHECK(texel_at(rgba, 20, 19, y).a == 0);
    }
}

#include "../src/parallel.h"

// Rows split across threads produce the serial bytes exactly: gradients with
// hard edges, repeats, radials, conics and blends; both blur variants.
void test_parallel_raster_is_byte_identical() {
    const LinearColor base{0.1f, 0.2f, 0.3f, 1.0f};
    LayoutContext ctx;
    const char* stacks[][2] = {
        {"repeating-linear-gradient(118deg, #f00 0 7px, #00f 7px 13px)", "radial-gradient(circle at 30% 40%, rgba(255,255,255,.4), transparent 60%)"},
        {"conic-gradient(from 20deg, red, yellow 30%, blue 30% 70%, red)", "linear-gradient(180deg, #123 0%, #456 60%, #789 100%)"},
        {"radial-gradient(ellipse at 18% 12%, rgba(179,136,255,.22) 0%, transparent 55%)", "linear-gradient(90deg, #ff7a8a, #74dcff)"},
    };
    for (const auto& stack : stacks) {
        std::vector<BackgroundLayer> layers(2);
        for (int i = 0; i < 2; ++i) {
            CHECK(parse_gradient(stack[i], LinearColor::black(), &layers[static_cast<size_t>(i)].gradient));
            layers[static_cast<size_t>(i)].is_gradient = true;
        }
        std::vector<uint8_t> serial, threaded;
        raster_thread_override() = 1;
        rasterize_background(layers, base, 700, 500, 700, 500, ctx, 16, &serial);
        raster_thread_override() = 4;
        rasterize_background(layers, base, 700, 500, 700, 500, ctx, 16, &threaded);
        CHECK(serial == threaded);
        for (const bool flat : {false, true}) {
            std::vector<uint8_t> a = serial, b = serial;
            raster_thread_override() = 1;
            if (flat) blur_flat_rgba(&a, 700, 500, 9.5); else blur_rgba(&a, 700, 500, 23.0);
            raster_thread_override() = 3;
            if (flat) blur_flat_rgba(&b, 700, 500, 9.5); else blur_rgba(&b, 700, 500, 23.0);
            CHECK(a == b);
        }
    }
    raster_thread_override() = 0;
}

// A wide blur rasterized and blurred on a coarse grid, then resampled, stays
// within four levels of the same blur done texel for texel: the grid is
// chosen so the coarse blur is exact, and what the resampling loses is below
// the eighth bit. Small blurs are left at full resolution.
void test_reduced_blur_matches_full() {
    LayoutContext ctx;
    CHECK(!reduced_blur_grid(300, 200, 12.0).reduced);
    CHECK(reduced_blur_grid(300, 200, 17.0).reduced);
    std::vector<BackgroundLayer> layers(1);
    CHECK(parse_gradient("radial-gradient(circle at 30% 40%, #f0a 0%, rgba(40,80,255,.6) 45%, transparent 70%)",
                         LinearColor::black(), &layers[0].gradient));
    layers[0].is_gradient = true;
    BorderRadii radii;
    radii.top_left = radii.bottom_right = {40, 40};
    radii.top_right = {12, 30};
    const LinearColor shadow{0.02f, 0.01f, 0.05f, 0.7f};
    for (const double sigma : {18.0, 30.0, 60.0}) {
        for (const bool flat : {true, false}) {
            const double w = 320, h = 180;
            const int pad = static_cast<int>(std::ceil(3 * sigma));
            const int tex_w = static_cast<int>(w) + 2 * pad, tex_h = static_cast<int>(h) + 2 * pad;
            const std::vector<BackgroundLayer> content = flat ? std::vector<BackgroundLayer>{} : layers;
            const LinearColor color = flat ? shadow : LinearColor{0.1f, 0.3f, 0.2f, 0.9f};
            std::vector<uint8_t> full;
            rasterize_background_padded(content, color, w, h, tex_w, tex_h, pad, &radii, ctx, 16, &full);
            if (flat) blur_flat_rgba(&full, tex_w, tex_h, sigma);
            else blur_rgba(&full, tex_w, tex_h, sigma);

            const ReducedBlur grid = reduced_blur_grid(tex_w - 2 * pad, tex_h - 2 * pad, sigma);
            CHECK(grid.reduced);
            CHECK(grid.width() * grid.height() * 4 <= tex_w * tex_h);
            std::vector<uint8_t> coarse, reduced;
            rasterize_background_padded(content, color, w, h, grid.width(), grid.height(), grid.pad,
                                        &radii, ctx, 16, &coarse);
            if (flat) blur_flat_rgba(&coarse, grid.width(), grid.height(), grid.sigma());
            else blur_rgba(&coarse, grid.width(), grid.height(), grid.sigma());
            upsample_blurred(coarse, grid, tex_w, tex_h, pad, &reduced);
            CHECK(reduced.size() == full.size());

            // Premultiplied, since a colour under no coverage is not a picture.
            int worst = 0;
            for (size_t i = 0; i + 3 < full.size(); i += 4) {
                for (int c = 0; c < 4; ++c) {
                    const int a = c == 3 ? full[i + 3] : full[i + c] * full[i + 3] / 255;
                    const int b = c == 3 ? reduced[i + 3] : reduced[i + c] * reduced[i + 3] / 255;
                    worst = std::max(worst, std::abs(a - b));
                }
            }
            // Part of the difference is the reference's: texel for texel, a
            // sigma of 18 rounds to box radius 18, which is a Gaussian of
            // sqrt(18 * 19) = 18.5, while the coarse grid's is exact.
            if (worst > 4) std::printf("  reduced blur sigma %g %s: worst %d levels\n", sigma, flat ? "flat" : "rgba", worst);
            CHECK(worst <= 4);
        }
    }
}

// Paint queues a pass's rasters and runs them together at its end. The pixels
// a host reads must be the ones the inline path makes -- the path a host
// render backend still takes, since it needs pixels when the texture is made
// -- and every queued texture must be filled by the time update returns.
namespace {

const char* kQueuedHtml =
    "<body><div class=card id=a>Alpha</div><div class=card id=b>Beta</div>"
    "<div class=blob></div><div class=ring></div><p class=glow>Shadowed</p>"
    "<div class=card id=c>Gamma</div><div class=card id=d>Delta</div></body>";
const char* kQueuedCss =
    "body { margin: 0; font-size: 18px; background: linear-gradient(180deg, #102 0%, #214 60%, #001 100%) }"
    ".card { width: 22em; height: 90px; margin: 30px; border-radius: 14px;"
    "  background: radial-gradient(circle at calc(20% + 1em) 30%, rgba(255,255,255,.3), transparent 60%),"
    "              repeating-linear-gradient(45deg, rgba(255,255,255,.05) 0 8px, transparent 8px 16px),"
    "              linear-gradient(135deg, #3a2 0%, #125 100%);"
    "  box-shadow: 0 12px 40px rgba(0,0,0,.6), 0 0 0 1px rgba(255,255,255,.2) }"
    "#b { box-shadow: 0 4px 12px rgba(80,0,0,.8) } #c { border-radius: 50% / 30% }"
    ".blob { width: 300px; height: 200px; filter: blur(24px);"
    "  background: radial-gradient(ellipse at 30% 40%, #f0a 0%, transparent 70%), #235 }"
    ".ring { width: 120px; height: 120px; border-radius: 50%;"
    "  background: conic-gradient(from -90deg, #7df 270deg, rgba(255,255,255,.06) 270deg) }"
    ".glow { color: #fff; text-shadow: 0 0 6px #0ff, 2px 2px 3px #000 }";

struct Captured {
    std::vector<std::vector<uint8_t>> pixels;   // in the order they were made
};

uint64_t captured_generate(void* user, const uint8_t* rgba, int32_t w, int32_t h) {
    auto* c = static_cast<Captured*>(user);
    c->pixels.emplace_back(rgba, rgba + static_cast<size_t>(w) * h * 4);
    return c->pixels.size();
}
uint64_t captured_compile(void*, const weva_vertex*, size_t, const uint32_t*, size_t) { return 1; }
void captured_render(void*, uint64_t, float, float, uint64_t) {}
void captured_release(void*, uint64_t) {}
void captured_scissor(void*, int32_t, int32_t, int32_t, int32_t, int32_t) {}

weva_document_t queued_document() {
    weva_config cfg{};
    cfg.viewport_width = 900;
    cfg.viewport_height = 700;
    cfg.use_user_agent_stylesheet = 1;
    weva_document_t d = weva_document_create(&cfg);
    CHECK(weva_document_add_css(d, kQueuedCss, std::strlen(kQueuedCss)) == WEVA_OK);
    CHECK(weva_document_load_html(d, kQueuedHtml, std::strlen(kQueuedHtml)) == WEVA_OK);
    return d;
}

// The published textures in id order: the order paint made them.
std::vector<std::vector<uint8_t>> published_textures(weva_document_t d) {
    size_t n = 0;
    const weva_texture* t = weva_document_textures(d, &n);
    std::map<uint64_t, std::vector<uint8_t>> by_id;
    for (size_t i = 0; i < n; ++i) {
        const size_t bytes = static_cast<size_t>(t[i].width) * t[i].height * 4;
        CHECK(t[i].rgba != nullptr);   // reserved and never filled would be null
        if (t[i].rgba) by_id[t[i].id].assign(t[i].rgba, t[i].rgba + bytes);
    }
    std::vector<std::vector<uint8_t>> out;
    for (auto& kv : by_id) out.push_back(std::move(kv.second));
    return out;
}

}  // namespace

void test_queued_rasters_match_inline() {
    // Each document here must rasterize for itself, not take the last one's.
    weva_set_raster_cache_limit(0);
    // Inline: a host backend takes every texture's pixels as it is made.
    Captured inline_pixels;
    {
        weva_document_t d = queued_document();
        weva_render_backend rb{};
        rb.user_data = &inline_pixels;
        rb.compile_geometry = captured_compile;
        rb.render_geometry = captured_render;
        rb.release_geometry = captured_release;
        rb.generate_texture = captured_generate;
        rb.set_scissor = captured_scissor;
        weva_document_set_render_backend(d, &rb);
        CHECK(weva_document_update(d, 0) == WEVA_OK);
        weva_document_destroy(d);
    }
    // Enough for the pass to hold both kinds of job: ones large enough to
    // split their own rows and ones that share the threads.
    CHECK(inline_pixels.pixels.size() >= 8);

    for (const int threads : {1, 4}) {
        raster_thread_override() = threads;
        weva_document_t d = queued_document();
        CHECK(weva_document_update(d, 0) == WEVA_OK);
        const auto queued = published_textures(d);
        CHECK(queued.size() == inline_pixels.pixels.size());
        CHECK(queued == inline_pixels.pixels);
        // A later update reuses the cached textures, still filled.
        CHECK(weva_document_update(d, 0.016) == WEVA_OK);
        CHECK(published_textures(d) == queued);
        weva_document_destroy(d);
    }
    raster_thread_override() = 0;
    weva_set_raster_cache_limit(kDefaultSharedRasterBytes);
}

// Pixels outlive their document for the next one that needs them: a document
// created again draws what the last rasterized, byte for byte, and only what
// depends on nothing but its key is shared.
void test_shared_raster_cache() {
    weva_set_raster_cache_limit(0);
    CHECK(weva_raster_cache_bytes() == 0);
    // The reference: nothing shared.
    weva_document_t d = queued_document();
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    const auto fresh = published_textures(d);
    weva_document_destroy(d);
    CHECK(weva_raster_cache_bytes() == 0);

    weva_set_raster_cache_limit(kDefaultSharedRasterBytes);
    d = queued_document();
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    CHECK(published_textures(d) == fresh);
    weva_document_destroy(d);
    const uint64_t held = weva_raster_cache_bytes();
    CHECK(held > 0);
    // Created again: the same pixels, and nothing new to keep.
    d = queued_document();
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    CHECK(published_textures(d) == fresh);
    CHECK(weva_raster_cache_bytes() == held);
    weva_document_destroy(d);

    // A background measured in viewport units is a different picture in a
    // different viewport, so the viewport is part of the key.
    const auto open_vw = [](double width) {
        weva_config cfg{};
        cfg.viewport_width = width;
        cfg.viewport_height = 400;
        cfg.use_user_agent_stylesheet = 1;
        weva_document_t doc = weva_document_create(&cfg);
        const char* css = "body { margin: 0 } #v { width: 300px; height: 200px;"
                          " background: radial-gradient(circle at 20vw 50%, #fa0, #024 30vw) }";
        const char* html = "<body><div id=v></div></body>";
        CHECK(weva_document_add_css(doc, css, std::strlen(css)) == WEVA_OK);
        CHECK(weva_document_load_html(doc, html, std::strlen(html)) == WEVA_OK);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
        return doc;
    };
    weva_set_raster_cache_limit(0);
    weva_document_t narrow_ref = open_vw(500), wide_ref = open_vw(900);
    const auto narrow_fresh = published_textures(narrow_ref), wide_fresh = published_textures(wide_ref);
    weva_document_destroy(narrow_ref);
    weva_document_destroy(wide_ref);
    CHECK(narrow_fresh != wide_fresh);
    weva_set_raster_cache_limit(kDefaultSharedRasterBytes);
    weva_document_t narrow = open_vw(500);
    weva_document_destroy(narrow);
    weva_document_t wide = open_vw(900);
    CHECK(published_textures(wide) == wide_fresh);
    weva_document_destroy(wide);

    // Font-relative units are measured in each document's own fonts, so they
    // are not shared at all.
    {
        weva_set_raster_cache_limit(kDefaultSharedRasterBytes);
        const uint64_t before = weva_raster_cache_bytes();
        weva_config cfg{};
        cfg.viewport_width = 640;
        cfg.viewport_height = 480;
        weva_document_t doc = weva_document_create(&cfg);
        const char* css = "#c { width: 200px; height: 100px;"
                          " background: linear-gradient(90deg, #123 3ch, #f80 9ch) }";
        const char* html = "<body><div id=c></div></body>";
        CHECK(weva_document_add_css(doc, css, std::strlen(css)) == WEVA_OK);
        CHECK(weva_document_load_html(doc, html, std::strlen(html)) == WEVA_OK);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
        weva_document_destroy(doc);
        CHECK(weva_raster_cache_bytes() == before);
    }

    // The bound holds, and zero empties it.
    weva_set_raster_cache_limit(held / 2);
    CHECK(weva_raster_cache_bytes() <= held / 2);
    weva_set_raster_cache_limit(0);
    CHECK(weva_raster_cache_bytes() == 0);
    weva_set_raster_cache_limit(kDefaultSharedRasterBytes);
}
