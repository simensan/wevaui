#include "check.h"
#include "weva/block_layout.h"
#include "weva/box_builder.h"
#include "weva/cascade.h"
#include "weva/dom.h"
#include "weva/font_metrics.h"
#include "weva/hit_test.h"
#include "weva/html.h"
#include "weva/positioning.h"
#include "weva/sticky.h"
#include "weva/user_agent_stylesheet.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace weva;

namespace {

struct CascadeStyles : StyleProvider {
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

struct Fixture {
    SymbolTable symbols;
    Ref<Document> doc;
    std::vector<std::unique_ptr<Stylesheet>> sheets;
    CascadeStyles styles;
    BoxTree tree;
    LayoutContext ctx;
    MonoFontMetrics metrics;
    BoxId root = kNoBox;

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
    bool layout(std::string_view html, double vw = 1000, double vh = 600,
                LayoutReuse* reuse = nullptr) {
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
        ctx.viewport_width_px = vw;
        ctx.viewport_height_px = vh;
        BlockLayout bl(&tree, ctx, &metrics, reuse);
        bl.layout_root(root, vw, vh);
        run_positioning(&tree, root, ctx, &bl);
        return true;
    }
    BoxId find(std::string_view id, BoxId from = -2) const {
        const BoxId start = from == -2 ? root : from;
        if (start == kNoBox) return kNoBox;
        const Box& b = tree[start];
        if (b.element && (b.element->get_attribute("id") == id || b.element->tag_name() == id)) {
            return start;
        }
        for (BoxId c : tree.children(start)) {
            const BoxId hit = find(id, c);
            if (hit != kNoBox) return hit;
        }
        return kNoBox;
    }
    const Box& box(std::string_view id) const { return tree[find(id)]; }
    // Root-relative origin, which is what the placement rules are stated in.
    std::pair<double, double> abs_pos(std::string_view id) const {
        double x = 0, y = 0;
        absolute_position(tree, find(id), &x, &y);
        return {x, y};
    }
};

bool near(double a, double b) { return std::fabs(a - b) < 1e-9; }

} // namespace

void test_relative_positioning() {
    // Absolute positioning also accepts a positioned ancestor; fixed
    // positioning only accepts the CSS properties that capture its viewport.
    // Mutate the same style so the combined query cannot retain stale flags.
    struct Case { const char* property; const char* value; bool captures; };
    const Case cases[] = {
        {"transform", "none", false}, {"transform", "translateX(0px)", true},
        {"translate", "0px", true}, {"rotate", "0deg", true}, {"scale", "1", true},
        {"filter", "none", false}, {"filter", "blur(0px)", true},
        {"perspective", "100px", true}, {"will-change", "opacity", false},
        {"will-change", "transform", true}, {"will-change", "filter", true},
        {"will-change", "perspective", true}, {"contain", "none", false},
        {"contain", "size", false}, {"contain", "layout", true},
        {"contain", "paint", true}, {"contain", "strict", true},
        {"contain", "content", true}
    };
    ComputedStyle style;
    Box box;
    for (auto position : {PositionType::Static, PositionType::Relative,
                          PositionType::Absolute, PositionType::Fixed, PositionType::Sticky}) {
        box.position = position;
        box.style = nullptr;
        auto kinds = containing_block_kinds(box);
        CHECK(kinds.absolute == (position != PositionType::Static));
        CHECK(!kinds.fixed);
        box.style = &style;
        for (const auto& test : cases) {
            style.set(test.property, test.value);
            kinds = containing_block_kinds(box);
            CHECK(kinds.absolute == (position != PositionType::Static || test.captures));
            CHECK(kinds.fixed == test.captures);
            CHECK(kinds.absolute == establishes_absolute_containing_block(box));
            CHECK(kinds.fixed == establishes_fixed_containing_block(box));
            style.unset(CssPropertyRegistry::instance().id_of(test.property));
            kinds = containing_block_kinds(box);
            CHECK(kinds.absolute == (position != PositionType::Static));
            CHECK(!kinds.fixed);
        }
    }
    // `relative` offsets the box from its in-flow position WITHOUT affecting
    // the flow: the sibling after it stays where it was.
    Fixture f;
    CHECK(f.css("div { display: block; height: 50px }"
                "#r { position: relative; top: 10px; left: 20px }"
                "#neg { position: relative; bottom: 5px; right: 5px }"
                "#over { position: relative; left: 7px; right: 100px }"));
    CHECK(f.layout("<body><div id=a></div><div id=r></div><div id=neg></div>"
                   "<div id=over></div><div id=after></div></body>"));

    CHECK(near(f.box("r").y, 50 + 10));
    CHECK(near(f.box("r").x, 20));
    // bottom/right push the other way.
    CHECK(near(f.box("neg").y, 100 - 5));
    CHECK(near(f.box("neg").x, -5));
    // §9.4.3 over-constrained: with both edges given, the start edge wins in
    // LTR and `right` is ignored.
    CHECK(near(f.box("over").x, 7));
    // The flow is untouched: `after` sits where it would have without any of
    // the offsets above.
    CHECK(near(f.box("after").y, 200));
}

void test_out_of_flow_relayout() {
    // The children of a pinned box were sized against the containing block's
    // PROVISIONAL width during block layout. Once the pin narrows the box, its
    // content must be re-laid or it keeps the wider measure and overflows.
    Fixture f;
    CHECK(f.css("#o { display: block; position: relative; width: 400px; height: 200px }"
                "#a { position: absolute; left: 0; right: 300px; font-size: 16px }"));
    CHECK(f.layout("<body><div id=o><div id=a>hello world</div></div></body>"));
    CHECK(near(f.box("a").width, 100));
    // 88px of text fits on one line in 100px; the point is that the runs were
    // re-measured against 100 rather than 400.
    int lines = 0;
    for (BoxId c : f.tree.children(f.find("a"))) {
        if (f.tree[c].kind == BoxKind::Line) ++lines;
    }
    CHECK(lines == 1);
    CHECK(near(f.tree[f.tree.child_at(f.find("a"), 0)].width, 100));
}

void test_absolute_auto_width_shrinks_to_fit() {
    // CSS 2.1 §10.3.7: one horizontal edge (or none) and an auto width is
    // shrink-to-fit. Block layout had sized the box against its containing
    // block as if in flow, so a `left: 0` label spanned the whole page.
    {
        Fixture f;
        CHECK(f.css("#a { position: absolute; top: 0; left: 0 }"));
        CHECK(f.layout("<body><div id=w><div id=a>x</div></div></body>"));
        CHECK(f.box("a").width > 0 && f.box("a").width < 100);
        CHECK(near(f.box("a").x, 0));
    }
    {
        // Right edge only: same width, placed against the right.
        Fixture f;
        CHECK(f.css("#a { position: absolute; top: 0; right: 0; padding: 0 5px }"));
        CHECK(f.layout("<body><div id=w><div id=a>x</div></div></body>"));
        const double w = f.box("a").width;
        CHECK(w > 10 && w < 100);
        CHECK(near(f.box("a").x, 1000 - w));
    }
    {
        // Both edges pinned still stretches; an explicit width is still kept.
        Fixture f;
        CHECK(f.css("#a { position: absolute; top: 0; left: 0; right: 0 }"
                    "#b { position: absolute; top: 0; left: 0; width: 40px }"));
        CHECK(f.layout("<body><div id=w><div id=a>x</div><div id=b>x</div></div></body>"));
        CHECK(near(f.box("a").width, 1000));
        CHECK(near(f.box("b").width, 40));
    }
}

void test_absolute_descendant_keeps_its_size_after_the_ancestor() {
    // An absolutely positioned box is sized before its descendants are
    // positioned: sizing it re-lays its content, and a descendant positioned
    // first had its shrink-to-fit width overwritten by that relayout.
    Fixture f;
    CHECK(f.css("#dlg { position: absolute; left: 30px; right: 30px; bottom: 26px;"
                "       padding: 34px 52px 30px 52px; min-height: 186px }"
                "#pill { position: absolute; top: -20px; left: 46px; padding: 6px 26px }"));
    CHECK(f.layout("<body><div id=w><div id=dlg><div id=pill>Timmy</div><p>Hi</p></div>"
                   "</div></body>"));
    CHECK(near(f.box("dlg").width, 940));
    const double w = f.box("pill").width;
    CHECK(w > 52 && w < 200);
    CHECK(near(f.box("pill").x, 46));
}

namespace {
// Reuses nothing. A LayoutReuse probe turns off the deferral of out-of-flow
// content to the positioning pass, so this lays a document out the long way:
// every positioned box in flow first, and again in positioning.
struct NoReuse : LayoutReuse {
    bool reuse_layout(BoxTree*, BoxId) override { return false; }
};

bool same_boxes(const BoxTree& a, BoxId x, const BoxTree& b, BoxId y, std::string* where) {
    const Box& p = a[x];
    const Box& q = b[y];
    // Two fixtures parse two DOMs, so elements are compared by tag.
    const std::string_view tp = p.element ? p.element->tag_name() : std::string_view();
    const std::string_view tq = q.element ? q.element->tag_name() : std::string_view();
    if (p.kind != q.kind || tp != tq || p.x != q.x || p.y != q.y ||
        p.width != q.width || p.height != q.height) {
        char buf[200];
        std::snprintf(buf, sizeof(buf), "<%.*s> %g,%g %gx%g vs %g,%g %gx%g",
                      p.element ? static_cast<int>(p.element->tag_name().size()) : 0,
                      p.element ? p.element->tag_name().data() : "", p.x, p.y, p.width, p.height,
                      q.x, q.y, q.width, q.height);
        *where = buf;
        return false;
    }
    std::vector<BoxId> ca, cb;
    for (BoxId c : a.children(x)) ca.push_back(c);
    for (BoxId c : b.children(y)) cb.push_back(c);
    if (ca.size() != cb.size()) { *where = "child count"; return false; }
    for (size_t i = 0; i < ca.size(); ++i)
        if (!same_boxes(a, ca[i], b, cb[i], where)) return false;
    return true;
}
} // namespace

void test_deferred_out_of_flow_layout_matches_full() {
    // An out-of-flow box that the positioning pass will lay out again at its
    // final size -- inset on each axis, and either shrink-to-fit or stretched
    // between top and bottom -- is not laid out in flow at all. That must be
    // invisible: every box ends where laying it out twice puts it.
    const char* css =
        "body { margin: 0; font-size: 16px }"
        "#stage { position: relative; width: 600px; height: 400px; display: flex }"
        "#overlay { position: fixed; inset: 0; display: flex; align-items: center;"
        "           justify-content: center; padding: 8px }"
        "#card { width: 50%; display: grid; grid-template-columns: 1fr 2fr; gap: 4px }"
        "#pill { position: absolute; top: -10px; left: 12px; padding: 2px 6px }"
        "#flexabs { position: absolute; top: 5px; left: 10px; padding: 3px }"
        "#narrow { position: relative; width: 100px; height: 50px }"
        "#wraps { position: absolute; bottom: 0; right: 0 }"
        "#column { position: absolute; top: 40px; bottom: 40px; left: 0; width: 120px;"
        "          display: flex; flex-direction: column; justify-content: space-between }"
        "#grid { display: grid; grid-template-columns: 100px 100px; position: relative }"
        "#gridabs { position: absolute; inset: 0 auto auto 0 }";
    const char* html =
        "<body><div id=stage>"
        "<div id=flexabs>flex item text</div>"
        "<div id=narrow><div id=wraps>several words that cannot fit on one short line</div></div>"
        "<div id=column><span>top</span><span>bottom</span></div>"
        "<div id=grid><div>a</div><div>b</div><div id=gridabs>over the grid</div></div>"
        "</div>"
        "<div id=overlay><div id=card><div id=pill>Title pill</div>"
        "<p>left</p><p>right column text that wraps across lines</p></div></div>"
        "</body>";
    Fixture deferred;
    CHECK(deferred.css(css));
    CHECK(deferred.layout(html));
    NoReuse none;
    Fixture full;
    CHECK(full.css(css));
    CHECK(full.layout(html, 1000, 600, &none));

    // Each of these takes the deferred path; a change to the predicate that
    // quietly turned it off would leave the comparison below vacuous.
    for (const char* id : {"overlay", "pill", "flexabs", "wraps", "column", "gridabs"})
        CHECK(positioning_replaces_layout(deferred.tree, deferred.find(id), deferred.ctx));
    // A static position on one axis keeps the in-flow layout.
    Fixture kept;
    CHECK(kept.css("#a { position: absolute; left: 0 }"));
    CHECK(kept.layout("<body><div id=a>x</div></body>"));
    CHECK(!positioning_replaces_layout(kept.tree, kept.find("a"), kept.ctx));

    std::string where;
    const bool same = same_boxes(deferred.tree, deferred.root, full.tree, full.root, &where);
    if (!same) std::printf("deferred out-of-flow layout differs: %s\n", where.c_str());
    CHECK(same);
    // Its max-content is wider than the 100px it has, so this one took the
    // min-content probe too, and wrapped at the available width.
    CHECK(near(deferred.box("wraps").width, 100));
    int lines = 0;
    for (BoxId c : deferred.tree.children(deferred.find("wraps")))
        if (deferred.tree[c].kind == BoxKind::Line) ++lines;
    CHECK(lines > 1);
}

// The pointer search skips every subtree its point lies outside of. The answer
// has to be the one the full walk gives, whatever moves or clips the boxes.
namespace {
void check_hits(Fixture& f, const char* name, double width, double height, double step) {
    compute_visual_overflow(&f.tree, f.root, f.ctx);
    // Scroll what can scroll, as far as half its content.
    for (BoxId id = 0; id < f.tree.size(); ++id) {
        Box& b = f.tree[id];
        if (!f.tree.valid(id) || !clips_overflow(b)) continue;
        double bottom = 0, right = 0;
        for (BoxId c : f.tree.children(id)) {
            bottom = std::max(bottom, f.tree[c].y + f.tree[c].height);
            right = std::max(right, f.tree[c].x + f.tree[c].width);
        }
        b.scroll_y = std::max(0.0, bottom - b.height) / 2;
        b.scroll_x = std::max(0.0, right - b.width) / 2;
    }
    resolve_sticky_offsets(&f.tree, f.root, f.ctx);
    size_t wrong = 0, hits = 0;
    for (const bool everything : {false, true}) {
        HitTestOptions quick;
        quick.ignore_pointer_events = quick.include_hidden = everything;
        HitTestOptions full = quick;
        full.exhaustive = true;
        for (double y = -3; y < height; y += step) {
            for (double x = -3; x < width; x += step) {
                const BoxId a = box_at_point(f.tree, f.root, x, y, &f.ctx, quick);
                const BoxId b = box_at_point(f.tree, f.root, x, y, &f.ctx, full);
                hits += b != kNoBox;
                if (a != b && ++wrong == 1)
                    std::printf("%s: (%g, %g) hits box %d, the full walk %d\n", name, x, y,
                                static_cast<int>(a), static_cast<int>(b));
            }
        }
    }
    CHECK(wrong == 0);
    CHECK(hits > 0);
}
}   // namespace

void test_hit_test_skips_only_what_cannot_be_hit() {
    struct Case { const char* name; const char* css; const char* html; };
    const Case cases[] = {
        {"moved out of its parent", "#p{width:20px;height:20px}#c{width:30px;height:30px;transform:translate(90px,70px) rotate(20deg)}"
         "#d{width:9px;height:9px;margin-left:60px}", "<div id=p><div id=c><div id=d></div></div></div>"},
        {"sticky", "#p{width:80px;height:60px;overflow:auto}#c{position:sticky;top:0;height:10px}#d{height:300px}",
         "<div id=p><div><div id=c></div><div id=d></div></div></div>"},
        {"absolute out of a scroller", "#o{position:relative;height:200px}#p{width:80px;height:60px;overflow:auto}"
         "#f{height:300px}#c{position:absolute;left:100px;top:150px;width:40px;height:40px}",
         "<div id=o><div id=p><div id=f><div><i id=c></i></div></div></div></div>"},
        {"absolute inside a scroller", "#p{position:relative;width:80px;height:60px;overflow:auto}#f{height:300px}"
         "#c{position:absolute;left:10px;top:90px;width:40px;height:40px}",
         "<div id=p><div id=f></div><div id=c></div></div>"},
        {"fixed under a transform", "#t{transform:translateX(30px);width:50px;height:50px;overflow:hidden}"
         "#c{position:fixed;left:10px;top:10px;width:90px;height:90px}#g{position:fixed;right:5px;bottom:5px;width:20px;height:20px}",
         "<div id=t><div id=c></div></div><div><div><i id=g>x</i></div></div>"},
        {"negative margins and overflow", "#p{width:50px;height:20px;margin:20px}#c{width:120px;height:90px;margin:-10px 0 0 -15px}"
         "#d{position:relative;left:70px;top:-15px;width:30px;height:30px;z-index:3}",
         "<div id=p><div id=c><div id=d></div></div></div><div id=q style='height:60px'>text under it</div>"},
        {"off with something on inside", "#p{pointer-events:none}#p>*{width:90px;height:20px}#c{pointer-events:auto;margin:3px 0 0 60px}"
         "#d{position:absolute;pointer-events:auto;left:120px;top:120px}",
         "<div id=p>loose text<div>off<div id=c>on</div></div><table><tr><td>off</table><div id=d></div></div>"},
        {"positioned cells", "td{padding:4px}#c{position:relative;left:80px;top:30px}#d{position:absolute;left:-20px;top:10px;width:60px;height:20px}",
         "<table><tr><td>a<td id=c>b<div id=d></div></table>"},
    };
    for (const Case& c : cases) {
        Fixture f;
        CHECK(f.css(std::string("body{margin:0}") + c.css));
        CHECK(f.layout(c.html, 200, 200));
        check_hits(f, c.name, 210, 210, 1.5);
    }
    // The sample pages, when the gate names their folder.
    const char* corpus = std::getenv("WEVA_INCREMENTAL_CORPUS");
    std::error_code missing;
    if (!corpus || !std::filesystem::is_directory(corpus, missing)) return;
    const auto read = [](const std::filesystem::path& p) {
        std::ifstream in(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    for (const auto& entry : std::filesystem::directory_iterator(corpus)) {
        if (entry.path().extension() != ".html") continue;
        auto sheet = entry.path();
        sheet.replace_extension(".css");
        Fixture f;
        f.css(read(sheet));
        CHECK(f.layout(read(entry.path()), 1280, 720));
        check_hits(f, entry.path().filename().string().c_str(), 1280, 720, 13);
    }
}

// What the visual-overflow pass keeps on each box answers for its whole
// subtree, so it has to match a walk of that subtree in every combination of
// clips, containing blocks and out-of-flow boxes.
void test_subtree_summaries_match_a_walk() {
    const auto escapes = [](const auto& self, const BoxTree& tree, BoxId id) -> bool {
        const Box& b = tree[id];
        if (b.position == PositionType::Absolute || b.position == PositionType::Fixed) {
            for (BoxId p = b.parent; p != kNoBox; p = tree[p].parent) {
                const ContainingBlockKinds kinds = containing_block_kinds(tree[p]);
                if (b.position == PositionType::Fixed ? kinds.fixed : kinds.absolute) break;
                if (clips_overflow(tree[p])) return true;
            }
        }
        for (BoxId c : tree.children(id))
            if (self(self, tree, c)) return true;
        return false;
    };
    unsigned seed = 7;
    const auto random = [&seed](unsigned n) { return (seed = seed * 1103515245u + 12345u) / 65536u % n; };
    int escaped = 0, scrolls = 0, stuck = 0;
    for (int round = 0; round < 60; ++round) {
        const auto markup = [&](const auto& self, int depth) -> std::string {
            const char* kinds[] = {"", "", "a", "f", "r", "s", "t", "h", "o", "r h", "t o", "a h", "f o", "i"};
            std::string out = "<div class='" + std::string(kinds[random(14)]) + "' style='width:" +
                std::to_string(random(90)) + "px;height:" + std::to_string(random(60)) + "px;margin:" +
                std::to_string(random(5)) + "px;border:" + std::to_string(random(3)) + "px solid'>";
            for (unsigned n = depth < 5 ? random(4) : 0; n > 0; --n) out += self(self, depth + 1);
            return out + "x</div>";
        };
        Fixture f;
        CHECK(f.css(".a{position:absolute;left:30px;top:9px}.f{position:fixed;right:4px;top:80px}.r{position:relative;"
                    "left:7px}.s{position:sticky;top:5px}.t{transform:rotate(9deg)}.h{overflow:hidden}"
                    ".o{overflow:auto;padding:3px}.i{display:inline-block}"));
        CHECK(f.layout("<body>" + markup(markup, 0) + markup(markup, 0) + markup(markup, 0) + "</body>", 200, 150));
        std::vector<BoxId> boxes;
        const auto collect = [&](const auto& self, BoxId id) -> void {
            boxes.push_back(id);
            for (BoxId c : f.tree.children(id)) self(self, c);
        };
        collect(collect, f.root);
        // Without the pass, everything is measured by walking.
        struct Walked { double w, h, sticky_x, sticky_y; bool escape; };
        std::vector<Walked> walked;
        for (BoxId id : boxes) f.tree[id].scroll_y = static_cast<double>(random(40));
        resolve_sticky_offsets(&f.tree, f.root, f.ctx);
        for (BoxId id : boxes) {
            CHECK(subtree_has_overflow_escape(f.tree, id));
            Walked w{};
            scrollable_overflow(f.tree, id, &w.w, &w.h);
            w.sticky_x = f.tree[id].sticky_offset_x;
            w.sticky_y = f.tree[id].sticky_offset_y;
            w.escape = escapes(escapes, f.tree, id);
            walked.push_back(w);
        }
        compute_visual_overflow(&f.tree, f.root, f.ctx);
        resolve_sticky_offsets(&f.tree, f.root, f.ctx);
        for (size_t i = 0; i < boxes.size(); ++i) {
            double w = 0, h = 0;
            scrollable_overflow(f.tree, boxes[i], &w, &h);
            CHECK(near(w, walked[i].w) && near(h, walked[i].h));
            CHECK(subtree_has_overflow_escape(f.tree, boxes[i]) == walked[i].escape);
            CHECK(near(f.tree[boxes[i]].sticky_offset_x, walked[i].sticky_x) &&
                  near(f.tree[boxes[i]].sticky_offset_y, walked[i].sticky_y));
            escaped += walked[i].escape;
            stuck += walked[i].sticky_y != 0;
            double mx = 0, my = 0;
            max_scroll(f.tree, boxes[i], &mx, &my);
            scrolls += my > 0;
        }
    }
    CHECK(escaped > 100 && scrolls > 100 && stuck > 10);
}
