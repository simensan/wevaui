#include "check.h"
#include "weva/at_import.h"
#include "weva/cascade.h"
#include "weva/components.h"
#include "weva/css_rule.h"
#include "weva/dom.h"
#include "weva/html.h"
#include "weva/image_decode.h"
#include "weva/image_store.h"
#include "weva/media.h"
#include "weva/selector.h"
#include "weva/variable_resolver.h"
#include "weva_c.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace weva;

// Markup and stylesheets a page author -- or a mod, or a save file -- controls.
// Each of these crashed or hung the engine: unbounded recursion on nesting the
// input chooses, or work exponential or cubic in its size. The checks pin the
// bound; the sanitizer build is what shows the stack survives.

namespace {

weva_document_t load(const std::string& css, const std::string& html) {
    weva_config cfg{};
    cfg.viewport_width = 400;
    cfg.viewport_height = 300;
    cfg.use_user_agent_stylesheet = 1;
    weva_document_t d = weva_document_create(&cfg);
    if (!css.empty()) weva_document_add_css(d, css.data(), css.size());
    weva_document_load_html(d, html.data(), html.size());
    return d;
}

std::string computed(weva_document_t d, const char* selector, const char* property) {
    char buf[256] = {};
    weva_element_computed_style(d, weva_document_query(d, selector), property, buf, sizeof(buf));
    return buf;
}

size_t tree_depth(const Node& root) {
    size_t deepest = 0;
    struct Frame { const Node* n; size_t depth; };
    std::vector<Frame> stack{{&root, 0}};
    while (!stack.empty()) {
        const Frame f = stack.back();
        stack.pop_back();
        if (f.depth > deepest) deepest = f.depth;
        for (const auto& c : f.n->children()) stack.push_back({c.get(), f.depth + 1});
    }
    return deepest;
}

// LSB-first bit writer for hand-built DEFLATE streams.
struct Bits {
    std::vector<uint8_t> bytes;
    int used = 8;
    void put(uint32_t value, int count) {
        for (int i = 0; i < count; ++i) {
            if (used == 8) { bytes.push_back(0); used = 0; }
            if (value & (1u << i)) bytes.back() |= static_cast<uint8_t>(1u << used);
            ++used;
        }
    }
    // Huffman codes go most significant bit first.
    void code(uint32_t value, int count) {
        for (int i = count - 1; i >= 0; --i) put((value >> i) & 1u, 1);
    }
};

} // namespace

// Past 512 open elements, new nodes attach to the current node's parent, as in
// Chrome: the markup stays whole and the tree stays 512 deep.
void test_hostile_html_depth() {
    std::string html;
    for (int i = 0; i < 200000; ++i) html += "<div>";
    html += "deep";
    SymbolTable symbols;
    ParseOptions opts;
    opts.strict = false;
    HtmlParseError err;
    Ref<Document> doc = parse_html(html, &symbols, opts, &err);
    CHECK(static_cast<bool>(doc));
    if (doc) {
        const size_t depth = tree_depth(*doc);
        CHECK(depth > 500);
        CHECK(depth <= 515);
    }
    doc = Ref<Document>();   // destruction recursed once per level

    // Shallow markup is untouched by the limit.
    Ref<Document> small = parse_html("<div><p><b>x</b></p></div>", &symbols, opts, &err);
    CHECK(static_cast<bool>(small) && tree_depth(*small) == 6);

    // And the whole pipeline renders the capped tree.
    std::string page;
    for (int i = 0; i < 3000; ++i) page += "<div>";
    page += "deep";
    weva_document_t d = load("", page);
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    weva_document_destroy(d);
}

// Every text token and formatting tag reconstructs the formatting list; with
// ten thousand open `<b>`s that was ten thousand stack scans per token.
void test_hostile_formatting_elements() {
    std::string html;
    for (int i = 0; i < 5000; ++i) html += "<b>x";
    SymbolTable symbols;
    ParseOptions opts;
    opts.strict = false;
    HtmlParseError err;
    // Cubic, this did not finish; there is no clock check, which a
    // sanitizer build on a busy machine would make flaky.
    Ref<Document> doc = parse_html(html, &symbols, opts, &err);
    CHECK(static_cast<bool>(doc));
}

// `:is(` nested past the limit drops the rule instead of recursing without end.
void test_hostile_selector_nesting() {
    std::string deep;
    for (int i = 0; i < 50000; ++i) deep += ":is(";
    deep += "p";
    for (int i = 0; i < 50000; ++i) deep += ")";
    CompiledSelector compiled;
    SelectorParseError err;
    CHECK(!parse_selector(deep, &compiled, &err));
    // Realistic nesting still parses.
    CHECK(parse_selector(":is(:not(:where(.a, :is(.b))))", &compiled, &err));

    weva_document_t d = load(deep + "{color:red}", "<p id=p>x</p>");
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    weva_document_destroy(d);
}

// Generic function and parenthesis nesting, and long calc() chains.
void test_hostile_value_nesting() {
    std::string fn = "#a{width:";
    for (int i = 0; i < 100000; ++i) fn += "f(";
    fn += "}";
    std::string parens = "#a{width:";
    for (int i = 0; i < 100000; ++i) parens += "(";
    parens += "}";
    std::string chain = "#a{width:calc(1px";
    for (int i = 0; i < 100000; ++i) chain += " + 1px";
    chain += ")}";
    for (const std::string* css : {&fn, &parens, &chain}) {
        weva_document_t d = load(*css, "<div id=a>x</div>");
        CHECK(weva_document_update(d, 0) == WEVA_OK);
        weva_document_destroy(d);
    }
    // A chain of reasonable length still computes.
    std::string ten = "#a{width:calc(1px";
    for (int i = 0; i < 9; ++i) ten += " + 1px";
    ten += ")}";
    weva_document_t d = load(ten, "<div id=a>x</div>");
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    double w = 0;
    CHECK(weva_element_bounds(d, weva_document_query(d, "#a"), nullptr, nullptr, &w, nullptr) == WEVA_OK);
    CHECK(w == 10);
    weva_document_destroy(d);
}

// Each custom property doubles the one before; thirty of them asked for a
// gigabyte per element. Past Chrome's 2 MiB the value is invalid.
void test_hostile_var_expansion() {
    std::string css = ":root{--a0:xxxxxxxx;";
    for (int i = 1; i <= 30; ++i) {
        css += "--a" + std::to_string(i) + ":var(--a" + std::to_string(i - 1) + ")var(--a" +
               std::to_string(i - 1) + ");";
    }
    css += "}#a{font-family:var(--a30)}#b{font-family:var(--a3)}";
    weva_document_t d = load(css, "<div id=a>x</div><div id=b>y</div>");
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    // Small expansions are unaffected.
    CHECK(computed(d, "#b", "font-family") == std::string(64, 'x'));
    weva_document_destroy(d);
}

// nth coefficients past int saturate instead of overflowing.
void test_hostile_nth_coefficients() {
    CompiledSelector compiled;
    SelectorParseError err;
    for (const char* s : {":nth-child(-2147483648n)", ":nth-child(n-2147483648)",
                          ":nth-child(99999999999n+99999999999)", ":nth-child(-99999999999n)",
                          ":nth-child(2147483647n-2147483647)"}) {
        CHECK(parse_selector(s, &compiled, &err));
    }
    weva_document_t d = load(":nth-child(-99999999999n+2){color:red}"
                             ":nth-child(n-99999999999){color:blue}",
                             "<p>1</p><p>2</p><p>3</p>");
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    weva_document_destroy(d);
    const NthExpression extreme{-2147483647 - 1, -2147483647 - 1};
    CHECK(!extreme.matches(1));
    const NthExpression largest{2147483647, 1};
    CHECK(largest.matches(1));
}

// Two instances in a template's own body ask for 2^32 clones, two templates
// that use each other do the same past the self-reference check, and so do
// two slots that each copy the page's children. A template 500 deep added 500
// levels per expansion, past the depth every recursive walk of the tree relies on.
void test_hostile_component_expansion() {
    std::string tall = "<template id=x>";
    for (int i = 0; i < 480; ++i) tall += "<div>";
    tall += "<x></x>";
    for (int i = 0; i < 480; ++i) tall += "</div>";
    tall += "</template><x></x>";
    const std::string cases[] = {
        "<template id=x><x></x><x></x></template><x></x>",
        "<template id=a><b2></b2><b2></b2></template><template id=b2><a></a><a></a></template><a></a>",
        "<template id=c1><c2><slot></slot><slot></slot></c2></template>"
        "<template id=c2><c1><slot></slot><slot></slot></c1></template><c1>text</c1>",
        tall};
    for (const std::string& html : cases) {
        SymbolTable symbols;
        ParseOptions opts;
        opts.strict = false;
        HtmlParseError err;
        Ref<Document> doc = parse_html(html, &symbols, opts, &err);
        CHECK(static_cast<bool>(doc));
        expand_components(doc.get());
        size_t nodes = 0;
        std::vector<const Node*> stack{doc.get()};
        while (!stack.empty()) {
            const Node* n = stack.back();
            stack.pop_back();
            ++nodes;
            for (const auto& c : n->children()) stack.push_back(c.get());
        }
        CHECK(nodes < 200000);
        CHECK(tree_depth(*doc) <= 515);
    }
}

// Every result here is empty or invalid, so the byte limit above never
// counts anything: 2^30 substitutions for one property.
void test_hostile_var_without_output() {
    std::string empty = ":root{--a0:var(--u,);";
    std::string failing = ":root{";
    for (int i = 1; i <= 30; ++i) {
        const std::string n = std::to_string(i), below = std::to_string(i - 1);
        empty += "--a" + n + ":var(--a" + below + ")var(--a" + below + ");";
        failing += "--a" + n + ":var(--a" + below + ",var(--a" + below + "));";
    }
    for (std::string css : {empty, failing}) {
        css += "}#a{color:var(--a30)}#b{color:var(--a30,red)}";
        weva_document_t d = load(css, "<div id=a>x</div><div id=b>y</div>");
        CHECK(weva_document_update(d, 0) == WEVA_OK);
        weva_document_destroy(d);
    }
}

// Thirty two-way `:host()` lists in one selector were 2^30 selectors.
void test_hostile_host_lists() {
    std::string html = "<template id=x><style>";
    for (int i = 0; i < 30; ++i) html += ":host(.a,.b) ";
    html += "{color:red} :host(.a,.b){color:lime}</style><p>t</p></template><x class=b></x><x></x>";
    weva_document_t d = load("x{color:blue}", html);
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    CHECK(computed(d, "x.b", "color") == "lime");
    CHECK(computed(d, "x.b + x", "color") == "blue");
    weva_document_destroy(d);
}

// A run of `not` and a run of parentheses recursed once each, in @media,
// @supports and `<style media>`.
void test_hostile_condition_nesting() {
    const MediaContext media;
    std::string nots, open, close;
    for (int i = 0; i < 50000; ++i) {
        nots += "not ";
        open += "(not ";
        close += ")";
    }
    CHECK(!evaluate_media_query(nots + "all", media));
    CHECK(!evaluate_media_query(open + "(width)" + close, media));
    CHECK(!evaluate_supports(nots + "(color: red)"));
    CHECK(!evaluate_supports(open + "(color: red)" + close));
    // Realistic nesting still evaluates.
    CHECK(evaluate_media_query("(((min-width: 1px) and (min-height: 1px)))", media));
    CHECK(evaluate_supports("(((color: red) and (not (nonsense: 1))))"));
}

// A progressive JPEG whose refinement scans carry no data: ten bytes a scan,
// and each visits every block of the picture. A header alone made the decoder
// allocate the whole picture.
void test_hostile_jpeg_scans() {
    const auto word = [](std::vector<uint8_t>* out, int v) {
        out->push_back(static_cast<uint8_t>(v >> 8));
        out->push_back(static_cast<uint8_t>(v));
    };
    const auto jpeg = [&](int side, int scans, size_t padding) {
        std::vector<uint8_t> b = {0xFF, 0xD8, 0xFF, 0xDB};
        word(&b, 67);
        b.push_back(0);
        b.insert(b.end(), 64, 1);
        b.insert(b.end(), {0xFF, 0xC2, 0, 11, 8});
        word(&b, side);
        word(&b, side);
        b.insert(b.end(), {1, 1, 0x11, 0});
        // An application segment, to make the file as long as wanted.
        for (; padding > 0; padding -= std::min<size_t>(padding, 60000)) {
            const size_t n = std::min<size_t>(padding, 60000);
            b.insert(b.end(), {0xFF, 0xEF});
            word(&b, static_cast<int>(n) + 2);
            b.insert(b.end(), n, 0);
        }
        for (int i = 0; i < scans; ++i) b.insert(b.end(), {0xFF, 0xDA, 0, 8, 1, 1, 0, 0, 0, 0x10});
        b.insert(b.end(), {0xFF, 0xD9});
        return b;
    };
    const auto many = jpeg(8192, 5000, 200000);
    CHECK(!decode_jpeg(many.data(), many.size()).valid());
    const auto header = jpeg(8192, 1, 0);
    CHECK(!decode_jpeg(header.data(), header.size()).valid());
    // The same construction decodes at a size and scan count a file can have.
    const auto fine = jpeg(64, 10, 0);
    CHECK(decode_jpeg(fine.data(), fine.size()).valid());
}

// Each stray end tag looked through every open element, and left a diagnostic
// of its own. The runs are bounded by the nearest block, by nothing at all, by a
// button and by a list item that hide the one asked for, and by a start tag.
void test_hostile_stray_end_tags() {
    const char* cases[][3] = {{"", "<div>", "</x>"}, {"", "<div>", "</section>"}, {"<p><button>", "<i>", "</p>"},
                              {"<li><div>", "<rt>", "</li>"}, {"<section>", "<i>", "<div></div>"}};
    for (const auto& [before, open, stray] : cases) {
        std::string html = before;
        for (int i = 0; i < 40000; ++i) html += open;
        for (int i = 0; i < 40000; ++i) html += stray;
        SymbolTable symbols;
        ParseOptions opts;
        opts.strict = false;
        std::vector<HtmlParseError> diagnostics;
        opts.diagnostics = &diagnostics;
        HtmlParseError err;
        CHECK(static_cast<bool>(parse_html(html, &symbols, opts, &err)));
        CHECK(diagnostics.size() <= 1000);
    }
}

// Every block reopened each `<b>` left open before it: 2 * 10^8 elements here.
void test_hostile_formatting_reopening() {
    std::string html;
    for (int i = 0; i < 20000; ++i) html += "<div><b id=" + std::to_string(i) + ">x</div>";
    SymbolTable symbols;
    ParseOptions opts;
    opts.strict = false;
    HtmlParseError err;
    Ref<Document> doc = parse_html(html, &symbols, opts, &err);
    CHECK(static_cast<bool>(doc));
    std::vector<const Node*> stack{doc.get()};
    size_t nodes = 0;
    for (; !stack.empty(); ++nodes) {
        const Node* n = stack.back();
        stack.pop_back();
        for (const auto& c : n->children()) stack.push_back(c.get());
    }
    CHECK(nodes < 20000 * 40);
}

// A DEFLATE stream of long back-references stops at the caller's limit.
void test_hostile_inflate_limit() {
    Bits b;
    b.put(1, 1);        // final block
    b.put(1, 2);        // fixed Huffman
    b.code(0x30 + 'a', 8);
    for (int i = 0; i < 100000; ++i) {
        b.code(0xC0 + (285 - 280), 8);   // length 258
        b.code(0, 5);                    // distance 1
    }
    b.code(0, 7);       // end of block
    std::vector<uint8_t> out;
    CHECK(inflate_deflate(b.bytes.data(), b.bytes.size(), &out, 4096));
    CHECK(out.size() == 4096);
    CHECK(out.back() == 'a');
    out.clear();
    CHECK(inflate_deflate(b.bytes.data(), b.bytes.size(), &out));
    CHECK(out.size() == 1 + 258u * 100000);
}

// An import graph that fans out is bounded in total, not only in depth.
void test_hostile_import_fanout() {
    Stylesheet sheet;
    CssParseError err;
    std::string root;
    for (int i = 0; i < 20; ++i) root += "@import \"a1.css\";";
    CHECK(parse_stylesheet(root, false, &sheet, &err));
    int loads = 0;
    const int resolved = expand_imports(&sheet, [&](std::string_view url, std::string* css) {
        ++loads;
        const int level = std::atoi(std::string(url.substr(1)).c_str());
        css->clear();
        for (int i = 0; i < 20; ++i) *css += "@import \"a" + std::to_string(level + 1) + ".css\";";
        *css += "p{color:red}";
        return true;
    });
    CHECK(loads <= 300);
    CHECK(resolved <= 300);
    CHECK(resolved > 0);
}

// `&#0;` is U+FFFD, not a NUL that cuts the value short.
void test_hostile_null_character_reference() {
    weva_document_t d = load("", "<p id=p title='a&#0;b'>c&#0;d</p>");
    weva_document_update(d, 0);
    char buf[32] = {};
    const size_t n = weva_element_attribute(d, weva_document_query(d, "#p"), "title", buf, sizeof(buf));
    CHECK(n == 5);
    CHECK(std::string(buf) == "a\xEF\xBF\xBD" "b");
    weva_document_destroy(d);
}

// Shrink-to-fit probed every nested inline-block three times per level, and a
// grid re-laid every nested stretched item twice: 3^depth and 2^depth. Twelve
// inline-blocks took 0.8 s and sixteen did not finish.
void test_hostile_nested_intrinsic_layout() {
    for (const char* css : {"div{display:inline-block}", "div{display:grid}",
                            "div{display:inline-block;padding:1px}",
                            "div{display:grid;padding:2%}", "div{float:left}",
                            "div{display:inline-grid}"}) {
        std::string html;
        for (int i = 0; i < 40; ++i) html += "<div>";
        html += "leaf text";
        weva_document_t d = load(css, html);
        CHECK(weva_document_update(d, 0) == WEVA_OK);
        // Height, not width: nested floats measure 0 wide here, a separate
        // divergence from Chrome recorded in the audit.
        double h = 0;
        CHECK(weva_element_bounds(d, weva_document_query(d, "div"), nullptr, nullptr, nullptr, &h) == WEVA_OK);
        CHECK(h > 0);
        weva_document_destroy(d);
    }
}

// Lengths and counts a page picks freely drew one mesh per dash or column: a
// dotted underline a billion pixels wide, two billion column rules. What a
// frame draws is bounded by what can show, however large the numbers are.
void test_hostile_paint_pattern_counts() {
    struct Drawn { size_t draws = 0, vertices = 0; };
    const auto draw = [](const std::string& css, const std::string& html) {
        weva_document_t d = load("body{margin:0;font:16px/20px monospace}" + css, html);
        CHECK(weva_document_update(d, 0) == WEVA_OK);
        Drawn total;
        const weva_draw* list = weva_document_draws(d, &total.draws);
        for (size_t i = 0; i < total.draws; ++i) total.vertices += list[i].vertex_count;
        weva_document_destroy(d);
        return total;
    };
    const struct { const char* css; const char* html; } pages[] = {
        {"div{column-count:2000000000;column-rule:1px solid}", "<div>x</div>"},
        {"div{column-count:2;column-gap:1e-9px;column-rule:1px dotted;height:100px}",
         "<div><p>a</p><p>b</p></div>"},
        {"span{text-decoration:underline dotted;letter-spacing:1000000000px}", "<span>ab</span>"},
        {"span{text-decoration:underline dashed;letter-spacing:1e17px}", "<span>ab</span>"},
        {"span{text-decoration:underline wavy;letter-spacing:1000000000px;transform:rotate(1deg);"
         "display:inline-block}", "<span>ab</span>"},
        {"table{border-collapse:collapse;height:1000000000px}td{border:1px dotted red}",
         "<table><tr><td>x</td></tr></table>"},
    };
    for (const auto& page : pages) {
        const Drawn total = draw(page.css, page.html);
        CHECK(total.draws < 64);
        CHECK(total.vertices < 200000);
    }
    // An ordinary dotted underline keeps its dots, in one draw.
    const Drawn plain = draw("", "<span>abcdefghij</span>");
    const Drawn dotted = draw("span{text-decoration:underline dotted}", "<span>abcdefghij</span>");
    CHECK(dotted.draws == plain.draws + 1);
    CHECK(dotted.vertices > plain.vertices + 4 * 20);
}

// The blur of a text shadow set the size of its texture, 61 MB for a run with
// a 1300px blur, and every line of every shadow has its own.
void test_hostile_text_shadow_textures() {
    const auto bytes = [](const std::string& shadow, const std::string& html) {
        weva_document_t d = load("p{margin:0;font:16px/20px monospace;text-shadow:" + shadow + "}", html);
        CHECK(weva_document_update(d, 0) == WEVA_OK);
        size_t count = 0, total = 0;
        const weva_texture* textures = weva_document_textures(d, &count);
        for (size_t i = 0; i < count; ++i) total += static_cast<size_t>(textures[i].width) * textures[i].height * 4;
        weva_document_destroy(d);
        return total;
    };
    std::string lines;
    for (int i = 0; i < 20; ++i) lines += "<p>line " + std::to_string(i) + "</p>";
    const size_t plain = bytes("none", lines);
    for (const char* blur : {"200px", "600px", "1300px", "1e9px"}) {
        CHECK(bytes(std::string("0 0 ") + blur + " red", lines) < plain + (size_t{8} << 20));
    }
    // An ordinary glow still has a texel per pixel, 24px of blur around it.
    CHECK(bytes("0 0 16px red", "<p>glow</p>") > plain + 75 * 60 * 4);
}

// Every sample of a gradient searched its stops one by one, which took ten
// seconds here and minutes on a box the size of a page.
void test_hostile_gradient_stops() {
    std::string stops;
    for (int i = 0; i < 100000; ++i) stops += i % 2 ? ",#000" : ",#fff";
    const std::string css = "div{width:400px;height:300px}#a{background:linear-gradient(33deg" + stops +
                            ")}#b{background:repeating-linear-gradient(33deg" + stops + " 90%)}";
    weva_document_t d = load(css, "<div id=a></div><div id=b></div>");
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    weva_document_destroy(d);
}

// Containers measure an item before they lay it out at its final size, and
// once more to stretch it: 2^depth or 3^depth layouts of what is inside.
void test_hostile_nested_containers() {
    struct Case {
        const char* css;
        const char* open;
        const char* close;
        double height;
    };
    const Case cases[] = {
        {".r{display:flex;flex:1}", "<div class=r><i></i>", "</div>", 10},
        {".r{display:flex;flex:1;padding:1px 0 0 1px}", "<div class=r><i></i>", "</div>", 50},
        {".r{display:flex;flex:1 1 40%;padding:0 1%}.r:nth-child(2n){flex-direction:column}",
         "<div class=r><i></i>", "</div>", -1},
        {".r{display:grid;grid-template-columns:1fr 1fr;overflow:hidden}", "<div class=r><i></i>", "</div>", 10},
        {".r{display:grid;grid-template-columns:auto 1fr}", "<div class=r><i></i>", "</div>", 10},
        {".r{overflow:hidden}i{float:left}", "<div class=r><i></i>", "</div>", 10},
        {".r{border-spacing:2px}", "<table class=r><tr><td><i></i>", "</table>", -1},
        {".r{border-collapse:collapse}td{border:1px solid}", "<table class=r><tr><td><i></i>", "</table>", -1},
        {".r{display:inline-flex;padding:1px}", "<div class=r><i></i>", "</div>", -1},
    };
    for (const Case& c : cases) {
        std::string html;
        for (int i = 0; i < 40; ++i) html += c.open;
        for (int i = 0; i < 40; ++i) html += c.close;
        weva_document_t d = load((std::string("i{display:block;width:10px;height:10px}") + c.css).c_str(), html);
        CHECK(weva_document_update(d, 0) == WEVA_OK);
        double h = 0;
        CHECK(weva_element_bounds(d, weva_document_query(d, ".r"), nullptr, nullptr, nullptr, &h) == WEVA_OK);
        if (c.height < 0 ? h < 10 : h != c.height) std::printf("%s: %g\n", c.css, h);
        CHECK(c.height < 0 ? h >= 10 : h == c.height);
        weva_document_destroy(d);
    }
    // No two of these layouts have the same width.
    std::string html, css = "i{display:block;height:10px}div{display:flex;flex:1}";
    for (int i = 0; i < 40; ++i) {
        const std::string n = std::to_string(i);
        html += "<div><i id=i" + n + "></i>";
        css += "#i" + n + "{width:" + std::to_string(5 + 1.0 / (i + 3)) + "px}";
    }
    weva_document_t d = load(css.c_str(), html);
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    weva_document_destroy(d);
}

// A line number or a column count is one token, whatever its size: a grid item
// over 100000 lines each way marked ten billion cells, and two billion columns
// drew a rule each.
void test_hostile_huge_track_numbers() {
    const auto height_of = [](weva_document_t d, const char* selector) {
        double h = -1;
        weva_element_bounds(d, weva_document_query(d, selector), nullptr, nullptr, nullptr, &h);
        return h;
    };
    weva_document_t d = load("i{display:block;height:5px}",
        "<div id=g style='display:grid'><i id=a style='height:20px;grid-row:1/100000;grid-column:1/100000'></i>"
        "<i id=b style='grid-row:99999;height:10px'></i><i id=c style='grid-area:span 100000/span 100000'></i>"
        "<i style='grid-area:99999999999/99999999999'></i><i style='grid-column:-100000/2'></i></div>");
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    CHECK(height_of(d, "#a") == 20 && height_of(d, "#b") == 10 && height_of(d, "#c") == 5);
    weva_document_destroy(d);

    d = load("#g{display:grid;grid-template-columns:repeat(1024,repeat(1024,1px 1px))}", "<div id=g><i>x</i></div>");
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    weva_document_destroy(d);

    d = load("", "<div id=m style='column-count:2000000000;column-rule:1px solid red'>text</div>");
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    CHECK(height_of(d, "#m") > 0 && height_of(d, "#m") < 30);
    weva_document_destroy(d);
}

// The probe results were stored under the height the last layout had left on
// the box, which differs between a probe and the layout after it: anything
// inside that reads a height made every level probe again.
void test_hostile_nested_intrinsic_layout_reading_heights() {
    for (const char* leaf : {"<p style='display:flex;flex-direction:column'>several words that wrap</p>",
                             "<p style='height:50%'>several words that wrap</p>",
                             "<p style='aspect-ratio:1'>several words that wrap</p>"}) {
        std::string html;
        for (int i = 0; i < 40; ++i) html += "<div>";
        weva_document_t d = load("body{width:50px}div{display:inline-block}", html + leaf);
        CHECK(weva_document_update(d, 0) == WEVA_OK);
        double h = 0;
        CHECK(weva_element_bounds(d, weva_document_query(d, "p"), nullptr, nullptr, nullptr, &h) == WEVA_OK);
        CHECK(h > 40);
        weva_document_destroy(d);
    }
}

// A flex container that outgrows its aspect ratio is laid out again, at every
// level.
void test_hostile_nested_aspect_ratios() {
    struct Row { const char* style; bool grows; };
    for (const Row& row : {Row{"display:flex;aspect-ratio:9", false}, Row{"display:flex;flex-direction:column;aspect-ratio:9", true},
                           Row{"display:flex;align-items:start;aspect-ratio:9", true}, Row{"display:grid;aspect-ratio:9", true}}) {
        std::string html;
        for (int i = 0; i < 40; ++i) html += "<div>";
        weva_document_t d = load("body{width:50px}div{" + std::string(row.style) + "}", html + "<p>several words that wrap</p>");
        CHECK(weva_document_update(d, 0) == WEVA_OK);
        double h = 0;
        CHECK(weva_element_bounds(d, weva_document_query(d, "p"), nullptr, nullptr, nullptr, &h) == WEVA_OK);
        CHECK((h > 40) == row.grows);
        weva_document_destroy(d);
    }
}

// Content nested at the parser's 512-level limit lays out, paints and hit
// tests on a 512 KB stack: half the 1 MB a Windows main thread gets. Nested
// inline-blocks are two frames of paint recursion a level, so boxes stop at
// kMaxBoxDepth.
namespace {
struct DeepJob {
    const char* css;
    bool finished = false;
};
void run_deep_job(DeepJob* job) {
    std::string html;
    for (int i = 0; i < 600; ++i) html += "<div>";
    html += "deep text here";
    weva_document_t d = load(job->css, html);
    job->finished = weva_document_update(d, 0) == WEVA_OK;
    weva_document_set_pointer(d, 5, 5, 0);
    job->finished = job->finished && weva_document_update(d, 0) == WEVA_OK;
    weva_document_destroy(d);
}
} // namespace
#ifdef _WIN32
#include <windows.h>
static DWORD WINAPI deep_thread(LPVOID p) { run_deep_job(static_cast<DeepJob*>(p)); return 0; }
static void run_on_small_stack(DeepJob* job) {
    HANDLE t = CreateThread(nullptr, 512 * 1024, deep_thread, job, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!t) return;
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}
#else
#include <pthread.h>
static void* deep_thread(void* p) { run_deep_job(static_cast<DeepJob*>(p)); return nullptr; }
static void run_on_small_stack(DeepJob* job) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    pthread_t t;
    if (pthread_create(&t, &attr, deep_thread, job) == 0) pthread_join(t, nullptr);
    pthread_attr_destroy(&attr);
}
#endif
void test_hostile_depth_fits_small_stack() {
#if defined(__SANITIZE_ADDRESS__)
    return;   // sanitizer frames are several times larger; the release build pins this
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return;
#endif
#endif
    for (const char* css : {"", "div{display:inline-block}", "div{display:inline-flex}",
                            "div{display:grid}", "div{display:table}", "div{float:left}"}) {
        DeepJob job{css};
        run_on_small_stack(&job);
        CHECK(job.finished);
    }
}

// Neither a directory, which opens as a file of 2^63 bytes on Linux, nor a
// number past every integer is a value to read.
void test_hostile_unreadable_values() {
    ImageStore images;
    CHECK(images.get("/") == nullptr);
    weva_document_t d = load("p{z-index:3;z-index:attr(data-z integer,7)}", "<p data-z=1e300>x</p>");
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    CHECK(computed(d, "p", "z-index") == "7");
    weva_document_destroy(d);
}

// What an element's own custom properties hold is bounded: names that double
// the one before stay as written past the limit, and are substituted, or
// refused, where they are used.
void test_hostile_custom_property_memory() {
    std::string css = "* { --a0: 0123456789";
    for (int i = 1; i <= 40; ++i) {
        const std::string before = std::to_string(i - 1);
        css += "; --a" + std::to_string(i) + ": var(--a" + before + ") var(--a" + before + ")";
    }
    css += " }";
    SymbolTable symbols;
    HtmlParseError he;
    ParseOptions o;
    o.strict = false;
    const auto doc = parse_html("<p id=t>x</p>", &symbols, o, &he);
    Stylesheet sheet;
    CssParseError ce;
    CHECK(parse_stylesheet(css, false, &sheet, &ce));
    CascadeEngine engine;
    engine.add_stylesheet(&sheet, DeclarationOrigin::Author);
    NullStateProvider state;
    ComputedStyle style;
    engine.compute(*doc->get_element_by_id("t"), state, nullptr, &style);
    size_t held = 0;
    for (const auto& [name, value] : style.custom_properties()) held += value.size();
    CHECK(held < size_t{1} << 19);
    CHECK_EQ(std::string(style.get("--a1")), "0123456789 0123456789");
    std::string used;
    CHECK(resolve_variables("var(--a14)", style, &used) && used.size() == (size_t{11} << 14) - 1);
}
