// CSS Grid Layout L1, the explicit-grid subset. Every case here was graded
// against the C# reference through the corpus first; these exist so a
// regression shows up in a second rather than in a corpus run.
#include "check.h"
#include "weva/block_layout.h"
#include "weva/box_builder.h"
#include "weva/cascade.h"
#include "weva/dom.h"
#include "weva/grid.h"
#include "weva/font_metrics.h"
#include "weva/html.h"
#include "weva/positioning.h"
#include "weva/user_agent_stylesheet.h"

#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace weva;

namespace {

bool near(double a, double b, double eps = 1e-6) { return std::fabs(a - b) < eps; }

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

struct Fixture {
    SymbolTable symbols;
    Ref<Document> doc;
    std::vector<std::unique_ptr<Stylesheet>> sheets;
    Styles styles;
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
    bool layout(std::string_view html, double vw = 1000, double vh = 600) {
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
    BoxId find(std::string_view id, BoxId from = -2) const {
        const BoxId start = from == -2 ? root : from;
        if (start == kNoBox) return kNoBox;
        const Box& b = tree[start];
        if (b.kind == BoxKind::Block && b.element && b.element->get_attribute("id") == id) {
            return start;
        }
        for (BoxId c : tree.children(start)) {
            const BoxId hit = find(id, c);
            if (hit != kNoBox) return hit;
        }
        return kNoBox;
    }
    const Box& box(std::string_view id) const { return tree[find(id)]; }
};

} // namespace

void test_grid_items() {
    // Chrome auto-repeat intrinsic matrix (24 exact layouts): an indefinite
    // contribution materializes one repetition, then applies item placement.
    // Re-layout the SAME tree after a wide pass to catch stale track floors.
    for (const char* parent : {"grid", "flex"}) for (const char* repeat : {"auto-fill", "auto-fit"}) {
        for (int span : {1, 2}) {
            Fixture fixture;
            CHECK(fixture.css(std::string("html,body{margin:0}#outer{display:") + parent +
                ";grid-template-columns:1fr 380px;gap:24px}#list{flex:1}#details{flex:0 0 380px;height:200px}"
                "#cards{display:grid;grid-template-columns:repeat(" + repeat +
                ",minmax(140px,1fr));gap:16px}.card{height:80px}"));
            std::string html = "<body><div id=outer><div id=list><div id=cards>";
            for (int item = 0; item < 11; ++item) html += item == 0
                ? "<div class=card style='grid-column:span " + std::to_string(span) + "'>Card</div>"
                : "<div class=card>Card</div>";
            html += "</div></div><div id=details>Details</div></div></body>";
            CHECK(fixture.layout(html, 1920, 600));
            for (double width : {1920.0, 960.0, 600.0, 1920.0}) {
                BlockLayout layout(&fixture.tree, fixture.ctx, &fixture.metrics);
                layout.layout_root(fixture.root, width, 600);
                run_positioning(&fixture.tree, fixture.root, fixture.ctx, &layout);
                const double expected_list = width - 404;
                CHECK(near(fixture.box("list").width, expected_list));
                CHECK(near(fixture.box("details").x, expected_list + 24));
                CHECK(near(fixture.box("details").width, 380));
            }
        }
    }
    // Edge-only grid reuse proves final track/area constraints before moving
    // any item. Check successive snapshots against complete fresh layouts,
    // including content distribution that moves each column differently.
    for (const char* alignment : {"start", "center", "end", "space-between"}) {
        const std::string css = std::string("#g{display:grid;box-sizing:border-box;width:400px;") +
            "grid-template-columns:80px 120px;gap:10px;padding:8px;border:2px solid;justify-content:" +
            alignment + "}.cell{height:30px;padding:5%;margin:2%}.bar{width:50%;height:4px}";
        const char* html = "<div id=g><div id=a class=cell><div class=bar></div></div>"
                           "<div id=b class=cell><div class=bar></div></div></div>";
        Fixture original;
        CHECK(original.css(css));
        CHECK(original.layout(html));
        Box previous = original.box("g");
        double positions[] = {original.box("a").x, original.box("b").x};
        for (int padding : {11, 12, 8}) {
            Fixture fresh;
            CHECK(fresh.css(css + "#g{padding-left:" + std::to_string(padding) + "px}"));
            CHECK(fresh.layout(html));
            const auto unchanged = previous.grid_sizing_inputs;
            GridEdgeReuseProbe probe;
            CHECK(probe_grid_edge_reuse(previous, fresh.box("g"), fresh.ctx, &probe));
            CHECK(previous.grid_sizing_inputs == unchanged);
            CHECK(probe.inline_offsets.size() == 2);
            for (size_t i = 0; i < probe.inline_offsets.size(); ++i) {
                const char* id = i == 0 ? "a" : "b";
                CHECK(probe.inline_offsets[i].first == original.box(id).element);
                positions[i] += probe.inline_offsets[i].second;
                CHECK(near(positions[i], fresh.box(id).x));
                CHECK(near(original.box(id).width, fresh.box(id).width));
                CHECK(near(original.box(id).y, fresh.box(id).y));
            }
            previous = fresh.box("g");
            previous.grid_sizing_inputs = probe.inputs;
        }
    }
    for (const char* extra : {
        "#g{grid-template-columns:minmax(0,1fr) minmax(0,1fr)}",
        "#g{grid-template-columns:20% 30%}", "#g{column-gap:5%}",
        "#g{row-gap:5%}", "#g{grid-template-rows:10%}",
        "#g{grid-template-columns:repeat(auto-fit,80px)}",
        "#b{position:absolute}", "#b{aspect-ratio:1/1}",
        "#b{display:grid;grid-template-columns:subgrid}", "#b{min-width:10%}"}) {
        Fixture f;
        CHECK(f.css(std::string("#g{display:grid;width:400px;box-sizing:border-box;padding:8px;") +
            "grid-template-columns:80px 120px}.cell{height:30px}" + extra));
        CHECK(f.layout("<div id=g><div id=a class=cell></div><div id=b class=cell></div></div>"));
        Box candidate = f.box("g");
        candidate.padding_left += 1;
        GridEdgeReuseProbe probe;
        CHECK(!probe_grid_edge_reuse(f.box("g"), candidate, f.ctx, &probe));
    }
    // Chrome 152 fr-intrinsic-reference.json: a definite allocation must not
    // erase fractional tracks' intrinsic exports. Fixed minima, unequal and
    // sub-unit factors, and spanning contributions all participate.
    struct IntrinsicCase { const char* tracks; int child; bool span; double extent; };
    for (const IntrinsicCase& c : {
        IntrinsicCase{"minmax(0,1fr) minmax(0,2fr)", 60, false, 130},
        IntrinsicCase{"minmax(0,1fr) minmax(0,2fr)", 120, false, 190},
        IntrinsicCase{"minmax(0,1fr) minmax(0,2fr)", 240, true, 240},
        IntrinsicCase{"minmax(100px,1fr) minmax(0,2fr)", 240, true, 310},
        IntrinsicCase{"80px minmax(0,2fr)", 240, true, 240},
        IntrinsicCase{"minmax(0,.25fr) minmax(0,.5fr)", 240, true, 182.5}}) {
        Fixture f;
        CHECK(f.css(std::string("#g{display:grid;width:400px;gap:10px;grid-template-columns:") +
            c.tracks + "}#a{width:40px;height:4px}#b{width:" + std::to_string(c.child) +
            "px;height:4px;" + (c.span ? "grid-column:1 / span 2" : "") + "}"));
        CHECK(f.layout("<div id=g><div id=a></div><div id=b></div></div>"));
        CHECK(near(f.box("g").grid_min_content, c.extent));
        CHECK(near(f.box("g").grid_max_content, c.extent));
    }
    // Grid export refresh is transactional: updated sizing records may be
    // chained across sibling mutations while the original layout remains
    // untouched. Compare each refreshed export with a complete fresh layout.
    for (const char* tracks : {"80px 120px", "minmax(0,1fr) minmax(0,2fr)",
                              "minmax(150px,1fr) minmax(20px,2fr)"}) {
        const std::string base = std::string("#g{display:grid;width:310px;gap:10px;grid-template-columns:") +
            tracks + "}.cell{padding:8px;box-sizing:border-box}.bar{width:100%;height:6px}";
        const char* html = "<div id=g><div id=a class=cell><div class=bar></div></div>"
                           "<div id=b class=cell><div class=bar></div></div></div>";
        Fixture original;
        CHECK(original.css(base));
        CHECK(original.layout(html));
        Box parent = original.box("g");
        const auto original_inputs = parent.grid_sizing_inputs;
        CHECK(original_inputs != nullptr);
        int left_a = 8, left_b = 8;
        for (int step = 0; step < 4; ++step) {
            const bool change_a = step % 2 == 0;
            if (change_a) left_a = step == 0 ? 11 : 8;
            else left_b = step == 1 ? 12 : 8;
            Fixture fresh;
            CHECK(fresh.css(base + "#a{padding-left:" + std::to_string(left_a) +
                "px}#b{padding-left:" + std::to_string(left_b) + "px}"));
            CHECK(fresh.layout(html));
            const char* id = change_a ? "a" : "b";
            Box measured = fresh.box(id);
            measured.element = original.box(id).element;
            GridItemExportProbe probe;
            CHECK(probe_grid_item_exports(parent, measured, fresh.ctx, &probe));
            CHECK(probe.inputs != parent.grid_sizing_inputs);
            CHECK(near(probe.minimum, fresh.box("g").grid_min_content));
            CHECK(near(probe.maximum, fresh.box("g").grid_max_content));
            CHECK(original.box("g").grid_sizing_inputs == original_inputs);
            parent.grid_sizing_inputs = probe.inputs;
            parent.grid_min_content = probe.minimum;
            parent.grid_max_content = probe.maximum;
        }
        Box unknown = original.box("a");
        unknown.element = original.box("g").element;
        GridItemExportProbe probe;
        CHECK(!probe_grid_item_exports(parent, unknown, original.ctx, &probe));
        CHECK(!probe_grid_item_exports(parent, original.box("a"), original.ctx, nullptr));
    }
    for (const char* css : {
        "#g{grid-template-columns:1fr 1fr}",
        "#g{grid-template-columns:auto auto}",
        ".cell{justify-self:start}", ".cell{width:50%}",
        ".cell{margin-left:auto}", ".cell{aspect-ratio:1/1}",
        ".cell:not(#a){aspect-ratio:1/1}",
        ".cell:not(#a){display:grid;grid-template-columns:subgrid}"}) {
        Fixture f;
        CHECK(f.css(std::string("#g{display:grid;width:300px;grid-template-columns:minmax(0,1fr) minmax(0,1fr)}") +
            ".cell{padding:8px}" + css));
        CHECK(f.layout("<div id=g><div class=cell id=a></div><div class=cell></div></div>"));
        GridItemExportProbe probe;
        CHECK(!probe_grid_item_exports(f.box("g"), f.box("a"), f.ctx, &probe));
    }
    // Chrome 152 fluid-grid-reference.json: definite fractional areas can be
    // allocated before content, even with unequal factors, minimum freezing,
    // fixed maximum clamping and overflowing descendants. Percentage edges
    // and descendants still resolve against the final area, not the grid.
    const char* fluid_tracks[] = {"minmax(0,1fr) minmax(0,2fr)",
        "minmax(150px,1fr) minmax(20px,2fr)",
        "minmax(100px,120px) minmax(0,1fr)"};
    const double first_areas[] = {100, 150, 120};
    for (int tracks = 0; tracks < 3; ++tracks) {
        for (const char* width : {"auto", "50%", "80px"}) {
            Fixture f;
            CHECK(f.css(std::string("body{margin:0}#g{display:grid;grid-template-columns:") +
                fluid_tracks[tracks] + ";gap:10px;width:310px}.item{box-sizing:border-box;width:" +
                width + ";padding:10%;border:2px solid;margin:5%}"
                ".bar{width:100%;height:6px}.nested{width:50%;height:4px}"
                ".overflow{width:500px;height:2px}"));
            CHECK(f.layout("<div id=g><div class=item id=x><div class=bar id=bar>"
                "<div class=nested id=inner></div></div><div class=overflow></div></div>"
                "<div class=item id=y><div class=bar></div></div></div>"));
            const double a = first_areas[tracks], b = 300 - a;
            const double height = std::max(a * .3 + 12, b * .3 + 10);
            const auto used_width = [&](double area) {
                return std::string_view(width) == "auto" ? area * .9 :
                       std::string_view(width) == "50%" ? area * .5 : 80.;
            };
            CHECK(near(f.box("g").height, height));
            CHECK(near(f.box("x").x, a * .05) && near(f.box("x").y, a * .05));
            CHECK(near(f.box("x").width, used_width(a)) && near(f.box("x").height, height - a * .1));
            CHECK(near(f.box("y").x, a + 10 + b * .05) && near(f.box("y").y, b * .05));
            CHECK(near(f.box("y").width, used_width(b)) && near(f.box("y").height, height - b * .1));
            CHECK(near(f.box("bar").x, a * .1 + 2) && near(f.box("bar").y, a * .1 + 2));
            CHECK(near(f.box("inner").width, (used_width(a) - a * .2 - 4) * .5));
            CHECK(near(f.box("x").parent_layout_input.available_width, a));
            CHECK(near(f.box("y").parent_layout_input.available_width, b));
            CHECK(!f.box("y").parent_inline_contribution_independent);
        }
    }
    // Chrome 152, percent-grid-reference.json (October 30 performance pass):
    // grid areas, not the 400px container, are the percentage basis. Keep
    // explicit-width auto margins and nested percentage descendants covered.
    for (const bool border_box : {false, true}) {
        for (const bool explicit_width : {false, true}) {
            for (const int left : {8, 11, 12, 80}) {
                Fixture f;
                const std::string css =
                    "body{margin:0}#g{display:grid;grid-template-columns:80px 120px;gap:10px;width:400px}"
                    ".item{box-sizing:" + std::string(border_box ? "border-box" : "content-box") +
                    ";width:" + (explicit_width ? "50%" : "auto") +
                    ";padding:10%;border:2px solid;margin:5%}.bar{height:6px;width:100%;background:#abc}"
                    ".nested{width:50%;height:4px}" +
                    (explicit_width ? "#y{margin-left:auto;margin-right:auto}" : "") +
                    (left == 8 ? "" : "#x{padding-left:" + std::to_string(left) + "px}");
                CHECK(f.css(css));
                CHECK(f.layout("<div id=g><div class=item id=x><div class=bar id=bar>"
                               "<div class=nested id=inner></div></div></div>"
                               "<div class=item id=y><div class=bar></div></div></div>"));
                const double frame = left + 8 + 4;
                const double expected_width = explicit_width
                    ? (border_box ? std::max(40.0, frame) : 40 + frame) : std::max(72.0, frame);
                CHECK(near(f.box("g").height, 46));
                CHECK(near(f.box("x").x, 4) && near(f.box("x").y, 4));
                CHECK(near(f.box("x").width, expected_width) && near(f.box("x").height, 38));
                CHECK(near(f.box("x").padding_right, 8) && near(f.box("x").margin_left, 4));
                CHECK(near(f.box("bar").x, left + 2) && near(f.box("bar").y, 10));
                CHECK(near(f.box("inner").width, (expected_width - frame) * .5));
                CHECK(near(f.box("y").x, explicit_width ? (border_box ? 120 : 106) : 96));
                CHECK(near(f.box("y").width, explicit_width ? (border_box ? 60 : 88) : 108));
                CHECK(near(f.box("y").height, 34));
                CHECK(near(f.box("x").parent_layout_input.available_width, 80));
                CHECK(near(f.box("y").parent_layout_input.available_width, 120));
                CHECK(near(f.box("g").grid_min_content, 210));
                CHECK(near(f.box("g").grid_max_content, 210));
            }
        }
    }
    {
        // An item in a FIXED track still gets its box model resolved. Skipping
        // that left padding, border and margin at zero, and the item's own
        // children were then placed at its content origin rather than inside
        // its padding.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 400px; grid-template-columns: 200px 1fr }"
                    "#a { padding: 16px }"
                    "#inner { height: 10px }"));
        CHECK(f.layout("<body><div id=g><div id=a><div id=inner></div></div></div></body>"));
        CHECK(near(f.box("a").width, 200));
        CHECK(near(f.box("inner").x, 16));
        CHECK(near(f.box("inner").y, 16));
    }
    {
        // A scroll container's automatic minimum size is zero, so it does not
        // force its row to grow to its content — it scrolls inside a row the
        // container's own height decides.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 200px; height: 100px }"
                    "#a { overflow-y: auto }"
                    ".tall { height: 300px }"));
        CHECK(f.layout("<body><div id=g><div id=a><div class=tall></div></div></div></body>"));
        CHECK(near(f.box("a").height, 100));
    }
    {
        // An out-of-flow child is not a grid item and takes no cell.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 200px; position: relative;"
                    "     grid-template-columns: 100px 100px }"
                    ".c { height: 10px }"
                    "#z { position: absolute; top: 0; left: 0; width: 5px; height: 5px }"));
        CHECK(f.layout("<body><div id=g><div id=z></div><div id=a class=c></div>"
                       "<div id=b class=c></div></div></body>"));
        CHECK(near(f.box("a").x, 0));
        CHECK(near(f.box("b").x, 100));
    }
}

void test_grid_areas() {
    // grid-template-areas names cells; an item claims the rectangle its area
    // covers, and spanning areas take every track they touch.
    Fixture f;
    CHECK(f.css("#g { display: grid; width: 300px;"
                "     grid-template-columns: 100px 100px 100px;"
                "     grid-template-rows: 40px 60px;"
                "     grid-template-areas: \"top top top\" \"a b b\" }"
                "#t { grid-area: top }"
                "#p { grid-area: a }"
                "#q { grid-area: b }"));
    CHECK(f.layout("<body><div id=g><div id=t></div><div id=p></div>"
                   "<div id=q></div></div></body>"));
    CHECK(near(f.box("t").x, 0) && near(f.box("t").y, 0));
    CHECK(near(f.box("t").width, 300) && near(f.box("t").height, 40));
    CHECK(near(f.box("p").x, 0) && near(f.box("p").y, 40));
    CHECK(near(f.box("p").width, 100));
    // `b` spans two columns.
    CHECK(near(f.box("q").x, 100) && near(f.box("q").y, 40));
    CHECK(near(f.box("q").width, 200) && near(f.box("q").height, 60));
}

void test_grid_line_placement() {
    // CSS Grid L1 §8.3 line-based placement and §8.5 sparse auto-placement.
    // Before this, grid-column / grid-row were never read and a page shell's
    // `grid-column: 3` sidebar landed in column 1.
    {
        // `grid-column: 3` locks the column; `1 / 3` spans two; `span 2` is
        // auto-placed at that width. The cursor rules decide the rows: b's
        // start (line 1) is before the cursor a left at line 3, so it drops a
        // row; c does not fit beside b and wraps to an implicit third row.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 300px;"
                    "     grid-template-columns: 100px 100px 100px;"
                    "     grid-template-rows: 40px 40px }"
                    "#a { grid-column: 3 }"
                    "#b { grid-column: 1 / 3 }"
                    "#c { grid-column: span 2 }"));
        CHECK(f.layout("<body><div id=g><div id=a></div><div id=b></div>"
                       "<div id=c></div></div></body>"));
        CHECK(near(f.box("a").x, 200) && near(f.box("a").y, 0));
        CHECK(near(f.box("a").width, 100));
        CHECK(near(f.box("b").x, 0) && near(f.box("b").y, 40));
        CHECK(near(f.box("b").width, 200));
        CHECK(near(f.box("c").x, 0) && near(f.box("c").y, 80));
        CHECK(near(f.box("c").width, 200));
    }
    {
        // Negative lines count from the end of the explicit grid; the
        // longhands and the four-part grid-area resolve the same way.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 300px;"
                    "     grid-template-columns: 100px 100px 100px;"
                    "     grid-template-rows: 40px 40px }"
                    "#a { grid-column: -2 / -1 }"
                    "#b { grid-column-start: 2; grid-row-start: 2 }"
                    "#c { grid-area: 1 / 1 / 3 / 2 }"));
        CHECK(f.layout("<body><div id=g><div id=a></div><div id=b></div>"
                       "<div id=c></div></div></body>"));
        CHECK(near(f.box("a").x, 200) && near(f.box("a").y, 0));
        CHECK(near(f.box("a").width, 100));
        CHECK(near(f.box("b").x, 100) && near(f.box("b").y, 40));
        CHECK(near(f.box("c").x, 0) && near(f.box("c").y, 0));
        CHECK(near(f.box("c").height, 80));
    }
    {
        // A row-locked item takes the first free column in its row past what
        // the step already put there; running past the explicit columns adds
        // an implicit auto track rather than wrapping.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 200px;"
                    "     grid-template-columns: 100px 100px; grid-template-rows: 40px }"
                    "#a { grid-row: 1 } #b { grid-row: 1 } #c { grid-row: 1 }"));
        CHECK(f.layout("<body><div id=g><div id=a></div><div id=b></div>"
                       "<div id=c></div></div></body>"));
        CHECK(near(f.box("a").x, 0) && near(f.box("a").y, 0));
        CHECK(near(f.box("b").x, 100) && near(f.box("b").y, 0));
        CHECK(near(f.box("c").x, 200) && near(f.box("c").y, 0));
    }
    {
        // A spanning auto item wraps when the remaining columns cannot hold
        // it, and the next item fills in after it.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 300px;"
                    "     grid-template-columns: 100px 100px 100px }"
                    ".c { height: 10px } #b { grid-column: span 2 }"));
        CHECK(f.layout("<body><div id=g><div id=a class=c></div><div id=a2 class=c></div>"
                       "<div id=b class=c></div><div id=d class=c></div></div></body>"));
        CHECK(near(f.box("a2").x, 100) && near(f.box("a2").y, 0));
        CHECK(near(f.box("b").x, 0) && near(f.box("b").y, 10));
        CHECK(near(f.box("b").width, 200));
        CHECK(near(f.box("d").x, 200) && near(f.box("d").y, 10));
    }
    {
        // A named area still wins, and a name that is not in the template
        // resolves to implicit lines after the explicit grid.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 200px;"
                    "     grid-template-columns: 100px 100px;"
                    "     grid-template-areas: \"x y\" }"
                    "#a { grid-area: y } #b { grid-area: nope }"));
        CHECK(f.layout("<body><div id=g><div id=a></div><div id=b></div></div></body>"));
        CHECK(near(f.box("a").x, 100));
        CHECK(near(f.box("b").x, 200));
    }
}

void test_grid_alignment() {
    // CSS Box Alignment in a grid container: *-items / *-self place an item
    // within its area, *-content places the tracks within the container.
    {
        // The modal idiom: place-items: center on a full-size grid centres a
        // fixed-size child. Before this the child was stretched to the cell
        // (an explicit width was overwritten) and sat at the origin.
        Fixture f;
        CHECK(f.css("#o { display: grid; place-items: center; width: 800px; height: 600px }"
                    "#m { width: 200px; height: 100px }"));
        CHECK(f.layout("<body><div id=o><div id=m></div></div></body>"));
        CHECK(near(f.box("m").width, 200) && near(f.box("m").height, 100));
        CHECK(near(f.box("m").x, 300) && near(f.box("m").y, 250));
    }
    {
        // Self overrides items; end and center in either axis.
        Fixture f;
        CHECK(f.css("#g { display: grid; grid-template-columns: 100px; grid-template-rows: 100px;"
                    "     justify-items: start; align-items: start }"
                    "#a { width: 50px; height: 20px; justify-self: end; align-self: center }"));
        CHECK(f.layout("<body><div id=g><div id=a></div></div></body>"));
        CHECK(near(f.box("a").x, 50) && near(f.box("a").y, 40));
    }
    {
        // Default stretch keeps an explicit width rather than widening it,
        // and an auto width under `start` fits its content.
        Fixture f;
        CHECK(f.css("#g { display: grid; grid-template-columns: 100px 100px;"
                    "     grid-template-rows: 30px; justify-items: start }"
                    "#a { width: 50px }"
                    "#b { justify-self: stretch }"));
        CHECK(f.layout("<body><div id=g><div id=a></div><div id=b>ab</div></div></body>"));
        CHECK(near(f.box("a").width, 50) && near(f.box("a").x, 0));
        CHECK(near(f.box("a").height, 30));
        CHECK(near(f.box("b").width, 100));
        Fixture g;
        CHECK(g.css("#g { display: grid; grid-template-columns: 100px; justify-items: start }"));
        CHECK(g.layout("<body><div id=g><div id=b>ab</div></div></body>"));
        CHECK(g.box("b").width > 0 && g.box("b").width < 100);
    }
    {
        // align-content: space-between against a min-height the rows do not
        // reach — the clamped height is definite and the rows spread over it.
        Fixture f;
        CHECK(f.css("#g { display: grid; grid-template-columns: repeat(2, 60px);"
                    "     grid-template-rows: repeat(2, 40px); align-content: space-between;"
                    "     min-height: 150px }"));
        CHECK(f.layout("<body><div id=g><div id=a></div><div id=b></div>"
                       "<div id=c></div><div id=d></div></div></body>"));
        CHECK(near(f.box("g").height, 150));
        CHECK(near(f.box("a").y, 0));
        CHECK(near(f.box("c").y, 110) && near(f.box("d").y, 110));
    }
    {
        // justify-content: center on fixed columns narrower than the container.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 300px; grid-template-columns: 100px 100px;"
                    "     justify-content: center }"
                    ".c { height: 10px }"));
        CHECK(f.layout("<body><div id=g><div id=a class=c></div><div id=b class=c></div>"
                       "</div></body>"));
        CHECK(near(f.box("a").x, 50) && near(f.box("b").x, 150));
    }
    {
        // With free space and no auto tracks, `normal` behaves as start: the
        // pre-existing case, unchanged.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 300px; grid-template-columns: 100px 100px }"
                    ".c { height: 10px }"));
        CHECK(f.layout("<body><div id=g><div id=a class=c></div><div id=b class=c></div>"
                       "</div></body>"));
        CHECK(near(f.box("a").x, 0) && near(f.box("b").x, 100));
    }
}

void test_grid_auto_track_contributions() {
    {
        // `justify-content: start` keeps auto columns at their content size
        // instead of stretching them over the free space, and an item's
        // min-width is part of that content size.
        Fixture f;
        CHECK(f.css("#g { display: grid; grid-template-columns: auto auto; gap: 10px;"
                    "     justify-content: start; width: 800px }"
                    ".c { min-width: 200px; display: flex }"));
        CHECK(f.layout("<body><div id=g><div id=a class=c>x</div><div id=b class=c>y</div>"
                       "</div></body>"));
        CHECK(near(f.box("a").width, 200) && near(f.box("a").x, 0));
        CHECK(near(f.box("b").width, 200) && near(f.box("b").x, 210));
        // ...while the default `normal` still stretches them.
        Fixture g;
        CHECK(g.css("#g { display: grid; grid-template-columns: auto auto; gap: 10px;"
                    "     width: 810px }"
                    ".c { min-width: 200px }"));
        CHECK(g.layout("<body><div id=g><div id=a class=c>x</div><div id=b class=c>y</div>"
                       "</div></body>"));
        CHECK(near(g.box("a").width, 400) && near(g.box("b").x, 410));
    }
    {
        // An overflow:hidden item sizes an auto row in an auto-height grid —
        // the grid is sized under a max-content constraint, so the row grows
        // to the item's contribution — and a centred sibling centres in it.
        Fixture f;
        CHECK(f.css("#g { display: grid; grid-template-columns: 200px 1fr; align-items: center;"
                    "     width: 800px }"
                    "#ctrl { overflow: hidden; height: 28px }"
                    "#lab { height: 10px }"));
        CHECK(f.layout("<body><div id=g><div id=lab></div><div id=ctrl></div></div></body>"));
        CHECK(near(f.box("g").height, 28));
        CHECK(near(f.box("lab").y, 9));
        CHECK(near(f.box("ctrl").y, 0));
    }
    {
        // In a DEFINITE-height grid the scroll container's automatic minimum
        // is zero: the row takes the container's height, not the item's.
        Fixture f;
        CHECK(f.css("#g { display: grid; grid-template-rows: auto; height: 100px; width: 200px }"
                    "#s { overflow: auto; height: 300px }"));
        CHECK(f.layout("<body><div id=g><div id=s></div></div></body>"));
        CHECK(near(f.box("g").height, 100));
        CHECK(near(f.box("s").y, 0));
    }
}

void test_grid_item_relaid_in_a_second_pass_drops_the_imposed_height() {
    // A grid inside a column flex is laid out more than once. The imposed
    // height a grid area stamped in the first pass must not survive into the
    // second, or a square item keeps its provisional height.
    Fixture f;
    CHECK(f.css("#col { display: flex; flex-direction: column; width: 400px }"
                "#g { display: grid; grid-template-columns: 80px 80px; gap: 10px }"
                ".f { aspect-ratio: 1 / 1; display: flex; align-items: center;"
                "     justify-content: center }"
                ".i { width: 10px; height: 10px }"));
    CHECK(f.layout("<body><div id=col><div id=g><div id=a class=f><div class=i></div></div>"
                   "<div id=b class=f><div class=i></div></div></div></div></body>"));
    CHECK(near(f.box("a").width, 80) && near(f.box("a").height, 80));
    CHECK(near(f.box("b").height, 80));
    CHECK(near(f.box("g").height, 80));
}

void test_grid_aspect_ratio_item_stretches_one_axis() {
    {
        // Auto row: the inline axis is stretched to the column and the height
        // follows from the ratio — the square is not stretched to the text
        // beside it. Chrome: 80 tall.
        Fixture f;
        CHECK(f.css("#g { display: grid; grid-template-columns: 80px 1fr; gap: 12px; width: 600px }"
                    "#sq { aspect-ratio: 1 / 1; display: flex; align-items: center;"
                    "      justify-content: center }"
                    "#body { height: 200px }"));
        CHECK(f.layout("<body><div id=g><div id=sq></div><div id=body></div></div></body>"));
        CHECK(near(f.box("sq").width, 80));
        CHECK(near(f.box("sq").height, 80));
        CHECK(near(f.box("g").height, 200));
    }
    {
        // Definite rows: the block axis is stretched to the row and the width
        // follows — 196 squares. That transferred size is then the items'
        // min-content contribution, so the `1fr` columns re-resolve to 196
        // and overflow the 500px grid (§12.1 step 3; Chrome puts the second
        // square at 204). The reference keeps the 119px columns.
        Fixture f;
        CHECK(f.css("#g { display: grid; grid-template-columns: repeat(4, 1fr);"
                    "     grid-template-rows: 1fr 1fr; gap: 8px; width: 500px; height: 400px }"
                    ".c { aspect-ratio: 1 / 1 }"));
        CHECK(f.layout("<body><div id=g><div id=a class=c></div><div id=b class=c></div>"
                       "<div class=c></div><div class=c></div><div class=c></div>"
                       "<div class=c></div><div class=c></div><div class=c></div></div></body>"));
        CHECK(near(f.box("a").height, 196));
        CHECK(near(f.box("a").width, 196));
        CHECK(near(f.box("b").x, 196 + 8));
    }
}

void test_grid_track_sizing_functions() {
    {
        // Intrinsic overflow and spanning items cannot enlarge fixed tracks.
        // Free-space alignment still runs after the track sizes are settled.
        Fixture f;
        CHECK(f.css("body{margin:0}#g{display:grid;width:200px;height:100px;gap:10px;"
                    "grid-template-columns:40px 60px;grid-template-rows:20px 30px;"
                    "justify-content:space-between;align-content:space-between}"
                    "#a{grid-column:1/3;grid-row:1;width:300px;height:70px}"
                    "#b{grid-column:1;grid-row:2;height:10px}#c{grid-column:2;grid-row:2;height:10px}"));
        CHECK(f.layout("<div id=g><div id=a></div><div id=b></div><div id=c></div></div>"));
        CHECK(near(f.box("a").width, 300));
        CHECK(near(f.box("b").width, 40));
        CHECK(near(f.box("c").width, 60));
        CHECK(near(f.box("c").x, 140));
        CHECK(near(f.box("b").y, 70));
        CHECK(near(f.box("g").grid_min_content, 110));
        CHECK(near(f.box("g").grid_max_content, 110));
    }
    {
        // A fixed max below its min is floored by the min. It cannot grow,
        // but an unequal minmax with room to grow must use normal sizing.
        Fixture f;
        CHECK(f.css("body{margin:0}#g{display:grid;width:200px;grid-template-columns:minmax(80px,20px) 20px}"
                    "#g>div{height:10px}"));
        CHECK(f.layout("<div id=g><div id=a></div><div id=b></div></div>"));
        CHECK(near(f.box("a").width, 80));
        CHECK(near(f.box("b").x, 80));
        CHECK(near(f.box("b").width, 20));
    }
    {
        Fixture f;
        CHECK(f.css("body{margin:0}#g{display:grid;width:300px;gap:10px;"
                    "grid-template-columns:minmax(20px,80px) auto 1fr}"
                    "#g>div{height:10px}#a{width:20px}#b{width:30px}"));
        CHECK(f.layout("<div id=g><div id=a></div><div id=b></div><div id=c></div></div>"));
        CHECK(near(f.box("b").x, 90));
        CHECK(near(f.box("c").x, 130));
        CHECK(near(f.box("c").width, 170));
    }
    {
        // minmax(80px, 1fr) minmax(80px, 2fr) minmax(80px, 1fr): the fr shares
        // 1:2:1 once every track's 80px minimum is met — 146/292/146 in 600px
        // with 8px gaps (Chrome and the reference).
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 600px; gap: 8px;"
                    "     grid-template-columns: minmax(80px, 1fr) minmax(80px, 2fr) minmax(80px, 1fr) }"
                    ".i { padding: 12px }"));
        CHECK(f.layout("<body><div id=g><div id=a class=i>A</div><div id=b class=i>B</div>"
                       "<div id=c class=i>C</div></div></body>"));
        CHECK(near(f.box("a").width, 146));
        CHECK(near(f.box("b").x, 154) && near(f.box("b").width, 292));
        CHECK(near(f.box("c").x, 454));
    }
    {
        // A fixed minimum wins over the fr share when the share is smaller.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 300px; grid-template-columns: minmax(200px, 1fr) 1fr }"
                    ".i { height: 10px }"));
        CHECK(f.layout("<body><div id=g><div id=a class=i></div><div id=b class=i></div></div></body>"));
        CHECK(near(f.box("a").width, 200));
        CHECK(near(f.box("b").width, 100));
    }
    {
        // minmax(100px, 200px): the track grows from its base toward its limit
        // with the free space and stops there; the rest goes to the auto track.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 600px; grid-template-columns: minmax(100px, 200px) auto }"
                    ".i { height: 10px }"));
        CHECK(f.layout("<body><div id=g><div id=a class=i></div><div id=b class=i></div></div></body>"));
        CHECK(near(f.box("a").width, 200));
        CHECK(near(f.box("b").width, 400));
    }
    {
        // repeat(auto-fill, minmax(140px, 1fr)) in 600px with 10px gaps: four
        // columns (4*140 + 3*10 = 590), each grown to (600 - 30) / 4.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 600px; gap: 10px;"
                    "     grid-template-columns: repeat(auto-fill, minmax(140px, 1fr)) }"
                    ".i { height: 10px }"));
        CHECK(f.layout("<body><div id=g><div id=a class=i></div><div id=b class=i></div>"
                       "<div class=i></div><div class=i></div><div id=e class=i></div></div></body>"));
        CHECK(near(f.box("a").width, 142.5));
        CHECK(near(f.box("b").x, 152.5));
        CHECK(near(f.box("e").y, 20));
        CHECK(near(f.box("g").height, 30));
    }
    {
        // auto-fit collapses the empty columns: two items in a 600px grid that
        // fits four get 295 each, not 142.5.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 600px; gap: 10px;"
                    "     grid-template-columns: repeat(auto-fit, minmax(140px, 1fr)) }"
                    ".i { height: 10px }"));
        CHECK(f.layout("<body><div id=g><div id=a class=i></div><div id=b class=i></div></div></body>"));
        CHECK(near(f.box("a").width, 295));
        CHECK(near(f.box("b").x, 305));
    }
    {
        // grid-auto-rows sizes the implicit rows; an indefinite-height grid
        // with `grid-auto-rows: 1fr` gives every row the tallest content.
        Fixture f;
        CHECK(f.css("#g { display: grid; width: 200px; grid-template-columns: 1fr 1fr;"
                    "     grid-auto-rows: 1fr }"
                    "#a { height: 30px } #b { height: 50px } #c { height: 10px }"));
        CHECK(f.layout("<body><div id=g><div id=a></div><div id=b></div><div id=c></div></div></body>"));
        CHECK(near(f.box("c").y, 50));
        CHECK(near(f.box("g").height, 100));
        Fixture h;
        CHECK(h.css("#g { display: grid; width: 200px; grid-template-columns: 1fr;"
                    "     grid-auto-rows: 40px 60px }"
                    ".i { height: 5px }"));
        CHECK(h.layout("<body><div id=g><div class=i></div><div class=i></div><div id=c class=i></div>"
                       "</div></body>"));
        CHECK(near(h.box("c").y, 100));
    }
    {
        // An item spanning two auto columns spreads its width over them.
        Fixture f;
        CHECK(f.css("#g { display: grid; grid-template-columns: auto auto; justify-content: start;"
                    "     width: 600px }"
                    "#w { grid-column: 1 / 3; width: 100px; height: 10px }"
                    "#a { width: 20px; height: 10px } #b { width: 20px; height: 10px }"));
        CHECK(f.layout("<body><div id=g><div id=w></div><div id=a></div><div id=b></div></div></body>"));
        CHECK(near(f.box("b").x, 50));
    }
}

void test_grid_aspect_ratio_item_takes_the_larger_transfer() {
    // With both axes stretched, each axis is the larger of its own stretch
    // and the size transferred from the other's: a square in a 195px column
    // and a 110px row is 195x195 (Chrome), just as one in a 119px column and
    // a 196px row is 196x196.
    Fixture f;
    CHECK(f.css("#g { display: grid; grid-template-columns: repeat(4, 1fr); grid-auto-rows: 110px;"
                "     gap: 16px; width: 828px }"
                ".sq { aspect-ratio: 1 / 1; display: flex }"));
    CHECK(f.layout("<body><div id=g><div id=a class=sq></div><div class=sq></div>"
                   "<div class=sq></div><div class=sq></div></div></body>"));
    CHECK(near(f.box("a").width, 195));
    CHECK(near(f.box("a").height, 195));
}

void test_grid_subgrid() {
    {
        // Columns: the child spans the parent's three columns and lays its
        // cells out on exactly those tracks.
        Fixture f;
        CHECK(f.css("#p { display: grid; grid-template-columns: 100px 200px 150px;"
                    "     grid-template-rows: 30px; width: 600px }"
                    "#c { display: grid; grid-column: 1 / 4; grid-template-columns: subgrid }"
                    ".cell { height: 30px }"));
        CHECK(f.layout("<body><div id=p><div id=c><div id=a class=cell></div>"
                       "<div id=b class=cell></div><div id=d class=cell></div></div></div></body>"));
        CHECK(near(f.box("c").width, 450));
        CHECK(near(f.box("a").width, 100) && near(f.box("b").x, 100));
        CHECK(near(f.box("b").width, 200) && near(f.box("d").x, 300));
        CHECK(near(f.box("d").width, 150));
    }
    {
        // Rows: the child spans two of the parent's rows, and items past them
        // are CLAMPED into the last of those rows.
        //
        // This test asserted implicit auto rows -- i3 at y=120, below the
        // subgrid's own 120px box -- which is what the code did and is not
        // what a browser does. CSS Grid L2 §9: a subgrid has no implicit
        // tracks in the subgridded axis. Chrome stacks the overflow in the
        // last row, and the harvest case this came from (SubgridAutoTracks-02)
        // says so directly.
        Fixture f;
        CHECK(f.css("#p { display: grid; grid-template-columns: 200px;"
                    "     grid-template-rows: 40px 80px 40px 80px; width: 200px; height: 400px }"
                    "#c { display: grid; grid-column: 1 / 2; grid-row: 1 / 3;"
                    "     grid-template-rows: subgrid; grid-auto-rows: subgrid }"
                    ".item { width: 10px }"));
        CHECK(f.layout("<body><div id=p><div id=c><div id=i1 class=item></div>"
                       "<div id=i2 class=item></div><div id=i3 class=item></div>"
                       "<div id=i4 class=item></div></div></div></body>"));
        CHECK(near(f.box("c").height, 120));
        CHECK(near(f.box("i1").height, 40));
        CHECK(near(f.box("i2").y, 40) && near(f.box("i2").height, 80));
        // Both overflow items land on the last subgridded row, on top of i2.
        CHECK(near(f.box("i3").y, 40));
        CHECK(near(f.box("i4").y, 40));
        // And the subgrid does not grow to hold them.
        CHECK(near(f.box("c").height, 120));
    }
    {
        // The parent's gap is the subgrid's gap, and the subgrid's own padding
        // comes off its edge tracks so the cells still line up with the
        // parent's columns.
        Fixture f;
        CHECK(f.css("#p { display: grid; grid-template-columns: 1fr 1fr; gap: 4px; width: 320px }"
                    "#c { display: grid; grid-column: 1 / 3; grid-template-columns: subgrid;"
                    "     padding: 0 10px }"
                    ".cell { height: 30px }"));
        CHECK(f.layout("<body><div id=p><div id=c><div id=a class=cell></div>"
                       "<div id=b class=cell></div></div></div></body>"));
        // Box x is relative to the child's border-box origin: the first cell
        // starts after the 10px padding and is the 158px track less that.
        CHECK(near(f.box("a").x, 10) && near(f.box("a").width, 148));
        CHECK(near(f.box("b").x, 162) && near(f.box("b").width, 148));
    }
}

void test_grid_stretched_rows_feed_back_into_columns() {
    // §12.1 steps 3-4. A `flex: 1` grid in a 300px column flex has a definite
    // height; its two auto rows stretch to 150 each, the aspect-ratio items
    // take 150 from the row, and that transferred size is their new
    // min-content contribution — the two `1fr` columns re-resolve to 150 and
    // overflow the 200px grid, as Chrome lays it out. Without a definite
    // height the columns keep their 100px share and the items are 100 squares.
    Fixture f;
    CHECK(f.css("#col { display: flex; flex-direction: column; height: 300px; width: 200px }"
                "#g { display: grid; grid-template-columns: repeat(2, 1fr); flex: 1 }"
                ".s { aspect-ratio: 1 / 1 }"));
    CHECK(f.layout("<body><div id=col><div id=g><div id=a class=s></div><div id=b class=s></div>"
                   "<div id=c class=s></div><div id=d class=s></div></div></div></body>"));
    CHECK(near(f.box("g").height, 300));
    CHECK(near(f.box("a").width, 150));
    CHECK(near(f.box("a").height, 150));
    CHECK(near(f.box("b").x, 150));
    CHECK(near(f.box("c").y, 150));

    Fixture g;
    CHECK(g.css("#g { display: grid; grid-template-columns: repeat(2, 1fr); width: 200px }"
                ".s { aspect-ratio: 1 / 1 }"));
    CHECK(g.layout("<body><div id=g><div id=a class=s></div><div id=b class=s></div></div></body>"));
    CHECK(near(g.box("a").width, 100));
    CHECK(near(g.box("a").height, 100));
    CHECK(near(g.box("g").height, 100));
}

// `grid-auto-flow` (CSS Grid L1 8.5). The port read neither half of it, so
// `column` laid out in rows -- a toolbar meant to run down the side came out
// across the top -- and `dense` packed sparsely.
// css-sizing-3 §5.2.1: while an intrinsic contribution is being computed, a
// percentage size behaves as `auto` -- for a replaced element with no intrinsic
// width, nothing at all.
//
// A `1fr` track is minmax(auto, 1fr), so an item that over-reports its
// automatic minimum beats the fr share and takes the whole grid. An INLINE
// <img style="width: 100%"> did exactly that: intrinsic_width read the width
// size_atoms had last stamped, which is the percentage already resolved
// against a concrete available width. A `display: block` image was always
// right, because a block child goes through block_child_contribution, which
// has excluded percentages from the start.
void test_grid_inline_atom_percentage_contribution() {
    {
        Fixture f;
        CHECK(f.css("body { margin: 0; font-family: monospace; font-size: 16px }"
                    "#g { display: grid; grid-template-columns: repeat(3, 1fr);"
                    "     gap: 24px; width: 1216px }"
                    ".c { padding: 20px }"
                    ".blk { display: block; width: 100%; height: 120px }"
                    ".inl { width: 100%; height: 200px }"));
        CHECK(f.layout("<body><div id=g><div id=a class=c><img class=blk></div>"
                       "<div id=b class=c><img class=blk></div>"
                       "<div id=c class=c><img class=inl></div></div></body>"));
        // (1216 - 48) / 3. The inline image must not take more than its third.
        CHECK(near(f.box("a").width, 389.3333, 1e-3));
        CHECK(near(f.box("b").width, 389.3333, 1e-3));
        CHECK(near(f.box("c").width, 389.3333, 1e-3));
    }
    {
        // The same for an inline-block, which is the other kind of atom -- and
        // one that HAS content, so its contribution is its content's rather
        // than zero. Its percentage width must still not be counted.
        Fixture f;
        CHECK(f.css("body { margin: 0; font-family: monospace; font-size: 16px }"
                    "#g { display: grid; grid-template-columns: repeat(2, 1fr);"
                    "     gap: 0; width: 400px }"
                    ".ib { display: inline-block; width: 100% }"));
        CHECK(f.layout("<body><div id=g><div id=a><span class=ib>x</span></div>"
                       "<div id=b>y</div></div></body>"));
        CHECK(near(f.box("a").width, 200));
        CHECK(near(f.box("b").width, 200));
    }
}

void test_grid_auto_flow_column() {
    {
        // Row flow, the default: four items across two columns fill left to
        // right, wrapping to a second row.
        Fixture f;
        CHECK(f.css("#g { display: grid; grid-template-columns: 100px 100px;"
                    "     grid-template-rows: 40px 40px; width: 400px }"
                    ".i { height: 40px }"));
        CHECK(f.layout("<body><div id=g><div id=a class=i></div><div id=b class=i></div>"
                       "<div id=c class=i></div><div id=d class=i></div></div></body>"));
        CHECK(near(f.box("a").x, 0) && near(f.box("a").y, 0));
        CHECK(near(f.box("b").x, 100) && near(f.box("b").y, 0));    // across first
        CHECK(near(f.box("c").x, 0) && near(f.box("c").y, 40));
        CHECK(near(f.box("d").x, 100) && near(f.box("d").y, 40));
    }
    {
        // Column flow: the same four fill top to bottom, wrapping to a second
        // COLUMN. Every position differs from the case above except the first.
        Fixture f;
        CHECK(f.css("#g { display: grid; grid-auto-flow: column;"
                    "     grid-template-columns: 100px 100px;"
                    "     grid-template-rows: 40px 40px; width: 400px }"
                    ".i { height: 40px }"));
        CHECK(f.layout("<body><div id=g><div id=a class=i></div><div id=b class=i></div>"
                       "<div id=c class=i></div><div id=d class=i></div></div></body>"));
        CHECK(near(f.box("a").x, 0) && near(f.box("a").y, 0));
        CHECK(near(f.box("b").x, 0) && near(f.box("b").y, 40));     // down first
        CHECK(near(f.box("c").x, 100) && near(f.box("c").y, 0));
        CHECK(near(f.box("d").x, 100) && near(f.box("d").y, 40));
    }
    {
        // A single-row template with column flow: items keep adding implicit
        // COLUMNS rather than wrapping, which is the toolbar case.
        Fixture f;
        CHECK(f.css("#g { display: grid; grid-auto-flow: column;"
                    "     grid-template-rows: 40px; width: 400px }"
                    ".i { height: 40px }"));
        CHECK(f.layout("<body><div id=g><div id=a class=i></div><div id=b class=i></div>"
                       "<div id=c class=i></div></div></body>"));
        CHECK(near(f.box("a").y, 0) && near(f.box("b").y, 0) && near(f.box("c").y, 0));
        CHECK(f.box("b").x > f.box("a").x);
        CHECK(f.box("c").x > f.box("b").x);
    }
}

// `dense` backfills; the sparse default does not.
void test_grid_auto_flow_dense() {
    // A wide item in the middle leaves a hole on the first row. Sparse leaves
    // it; dense puts the next item that fits into it.
    const char* html = "<body><div id=g><div id=a class=i></div>"
                       "<div id=wide class=i></div><div id=c class=i></div></div></body>";
    {
        Fixture f;
        CHECK(f.css("#g { display: grid; grid-template-columns: 50px 50px 50px; width: 300px }"
                    ".i { height: 20px } #wide { grid-column: span 3 }"));
        CHECK(f.layout(html));
        // `a` at (0,0); `wide` needs three columns so it drops to row 2;
        // `c` follows it on row 3 rather than filling the hole beside `a`.
        CHECK(near(f.box("a").y, 0));
        CHECK(near(f.box("wide").y, 20));
        CHECK(near(f.box("c").y, 40));
    }
    {
        Fixture f;
        CHECK(f.css("#g { display: grid; grid-auto-flow: row dense;"
                    "     grid-template-columns: 50px 50px 50px; width: 300px }"
                    ".i { height: 20px } #wide { grid-column: span 3 }"));
        CHECK(f.layout(html));
        CHECK(near(f.box("a").y, 0));
        CHECK(near(f.box("wide").y, 20));
        // Dense looks back: `c` fills the hole on the first row.
        CHECK(near(f.box("c").y, 0));
        CHECK(near(f.box("c").x, 50));
    }
}

void test_grid_aspect_ratio_border_feedback_preserves_auto_height() {
    for (const char* sizing : {"content-box", "border-box"}) {
        Fixture f;
        CHECK(f.css(std::string("#g{display:grid;width:400px;grid-template-columns:repeat(2,1fr);align-content:start}"
            ".slot{display:flex;aspect-ratio:1;border:1px solid;box-sizing:") + sizing +
            "}.wide{border-left-width:3px}"));
        CHECK(f.layout("<div id=g><div id=a class='slot wide'>X</div><div id=b class=slot>X</div>"
            "<div id=c class=slot>X</div><div id=d class='slot wide'>X</div></div>"));
        const double width = std::string(sizing) == "content-box" ? 202 : 200;
        CHECK(near(f.box("g").height,400));
        CHECK(near(f.box("a").width,width));
        CHECK(near(f.box("b").x,width));
        CHECK(near(f.box("c").y,width));
        CHECK(near(f.box("d").height,200));
    }
}

void test_grid_named_lines_repeat_and_implicit_tracks() {
    // Auto placement must see the full implicit grid, including definite
    // columns belonging to items whose rows have not been placed yet.
    for (bool column_flow : {false, true}) {
        Fixture flow;
        CHECK(flow.css(column_flow
            ? "#g{display:grid;grid-auto-flow:column;grid-template-rows:40px 40px;grid-auto-rows:30px;grid-auto-columns:20px}#x{grid-row:3}#z{grid-row:5}"
            : "#g{display:grid;grid-template-columns:40px 40px;grid-auto-columns:30px;grid-auto-rows:20px}#x{grid-column:3}#z{grid-column:5}"));
        CHECK(flow.layout("<div id=g><div id=x>X</div><div id=y>Y</div><div id=z>Z</div></div>"));
        CHECK(near(column_flow ? flow.box("y").y : flow.box("y").x,110));
        CHECK(near(column_flow ? flow.box("y").x : flow.box("y").y,0));
        CHECK(near(column_flow ? flow.box("z").y : flow.box("z").x,140));
    }
    Fixture implicit;
    for (bool dense : {false, true}) {
        Fixture columns;
        CHECK(columns.css(std::string("#g{display:grid;grid-template-columns:40px 40px;grid-auto-rows:20px;grid-auto-flow:row") +
            (dense ? " dense" : "") + "}#x,#y{grid-column:2}#z{grid-column:1}"));
        CHECK(columns.layout("<div id=g><div id=x>X</div><div id=y>Y</div><div id=z>Z</div></div>"));
        CHECK(near(columns.box("z").y,dense ? 0 : 40));
        Fixture rows;
        CHECK(rows.css(std::string("#g{display:grid;grid-template-columns:40px 40px;grid-auto-columns:30px;grid-auto-rows:20px;grid-auto-flow:row") +
            (dense ? " dense" : "") + "}#x{grid-row:1;grid-column:2}#y{grid-row:1;grid-column:span 2}#z{grid-row:1}"));
        CHECK(rows.layout("<div id=g><div id=x>X</div><div id=y>Y</div><div id=z>Z</div></div>"));
        CHECK(near(rows.box("z").x,dense ? 0 : 140));
    }
    CHECK(implicit.css("#g{display:grid;grid-auto-columns:20px;grid-auto-rows:15px;justify-content:start}#x{grid-area:missing}"));
    CHECK(implicit.layout("<div id=g><div id=x>X</div></div>"));
    CHECK(near(implicit.box("x").x,20));
    CHECK(near(implicit.box("x").y,15));

    Fixture edges;
    CHECK(edges.css("#g{display:grid;grid-template-columns:[a-start]40px 50px;grid-template-rows:30px;"
        "grid-template-areas:'. a'}#x{grid-area:a}"));
    CHECK(edges.layout("<div id=g><div id=x>X</div></div>"));
    CHECK(near(edges.box("x").x,0));
    CHECK(near(edges.box("x").width,90));

    Fixture f;
    CHECK(f.css("#g{display:grid;grid-template-columns:[start] repeat(3,[A] 40px [B] 50px) [end];"
        "grid-template-rows:30px;grid-auto-columns:20px;gap:2px}#x{grid-column:A 2 / B 3;height:10px}"));
    CHECK(f.layout("<div id=g><div id=x>X</div></div>"));
    CHECK(near(f.box("x").x,94));
    CHECK(near(f.box("x").width,134));
    Fixture area;
    CHECK(area.css("#g{display:grid;grid-template-columns:120px 180px;grid-template-rows:30px 40px;"
        "grid-auto-columns:20px;grid-auto-rows:15px;gap:2px}#x{grid-area:missing;height:10px}"));
    CHECK(area.layout("<div id=g><div id=x>X</div></div>"));
    CHECK(near(area.box("x").x,326));
    CHECK(near(area.box("x").y,91));
    CHECK(near(area.box("x").width,20));
    Fixture leading;
    CHECK(leading.css("#g{display:grid;grid-template-columns:[A]40px [B]50px;grid-auto-columns:20px 25px;gap:2px}"
        "#x{grid-column:-2 missing / -1 missing}#y{grid-column:A / B}"));
    CHECK(leading.layout("<div id=g><div id=x>X</div><div id=y>Y</div></div>"));
    CHECK(near(leading.box("x").x,0));
    CHECK(near(leading.box("x").width,20));
    CHECK(near(leading.box("y").x,49));
    CHECK(near(leading.box("y").width,40));
}

void test_grid_stretch_respects_bounds_and_margins() {
    for (const char* sizing : {"content-box", "border-box"}) {
        Fixture f;
        CHECK(f.css(std::string("#g{display:grid;grid-template-columns:40px;grid-template-rows:28px}"
            "#x{box-sizing:") + sizing + ";padding:3px;border:2px solid;min-width:70px;min-height:34px;max-width:20px;max-height:10px}"));
        CHECK(f.layout("<div id=g><div id=x>X</div></div>"));
        const double extra = std::string(sizing) == "content-box" ? 10 : 0;
        CHECK(near(f.box("x").width,70 + extra));
        CHECK(near(f.box("x").height,34 + extra));
    }
    Fixture f;
    CHECK(f.css("#g{display:grid;grid-template-columns:40px 40px;grid-template-rows:28px}"
        "#x{margin:5px}#y{max-width:20px;max-height:10px}"));
    CHECK(f.layout("<div id=g><div id=x>X</div><div id=y>Y</div></div>"));
    CHECK(near(f.box("x").x,5) && near(f.box("x").y,5));
    CHECK(near(f.box("x").width,30) && near(f.box("x").height,18));
    CHECK(near(f.box("y").width,20) && near(f.box("y").height,10));
}
