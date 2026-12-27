// The incremental update, checked the only way that means anything: against
// the same document built from scratch.
//
// An update used to run the whole pipeline every time -- cascade, box build,
// layout, paint -- so its output was correct by construction. Now it skips
// whatever the cascade's diff says did not change, and a wrong skip leaves a
// stale document on screen rather than failing. So every case here mutates a
// live document, and then asserts that its draw list is IDENTICAL, to the
// vertex, to a fresh document that was given the mutated state up front.
//
// The mutations are chosen to land on each tier the classifier can pick:
// nothing at all, paint-only, layout, and a change to which boxes exist.
#include "check.h"
#include "weva_c.h"
#include "weva/font_interface.h"
#include "frame_compare.h"
#include "select_autoscroll_fixture.h"
#include "text_autoscroll_fixture.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <map>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <iterator>

namespace {
struct IncrementalBindingData {
    std::map<std::string, std::string> values;
    int rows = 2;
    static int count(void* user, const char* path) {
        return std::strcmp(path, "Items") == 0 ? static_cast<IncrementalBindingData*>(user)->rows : -1;
    }
    static size_t read(void* user, const char* path, char* out, size_t capacity, int* found) {
        const auto& values = static_cast<IncrementalBindingData*>(user)->values;
        const auto it = values.find(path);
        *found = it != values.end();
        if (!*found) return 0;
        const auto& value = it->second;
        if (out && capacity) {
            const size_t n = std::min(value.size(), capacity - 1);
            std::memcpy(out, value.data(), n); out[n] = 0;
        }
        return value.size();
    }
};
}

namespace {

const char* kHtml =
    "<div id=a class=card>Alpha <b>bold</b> text</div>"
    "<div id=b class=card>Beta</div>"
    "<ul><li>one</li><li>two</li></ul>";

const char* kCss =
    ".card { background: #234; color: #eee; padding: 8px; margin: 4px;"
    "        border: 2px solid #567; border-radius: 6px;"
    "        box-shadow: 0 4px 12px rgba(0,0,0,0.4) }"
    ".hot { background: linear-gradient(180deg, #f80, #a40) }"
    ".wide { width: 300px }"
    ".gone { display: none }"
    "li { padding: 2px }";

// Mutates a live document, updates it, and checks the result against a
// document that was born that way.
void check_mutation(const char* label, const char* attr_name, const char* attr_value) {
    weva_config c = config();
    weva_document_t d = weva_document_create(&c);
    weva_document_add_css(d, kCss, std::strlen(kCss));
    weva_document_load_html(d, kHtml, std::strlen(kHtml));
    weva_document_update(d, 0);

    const weva_element_t a = weva_document_query(d, "#a");
    CHECK(a != WEVA_ELEMENT_NONE);
    CHECK(weva_element_set_attribute(d, a, attr_name, attr_value) == WEVA_OK);
    weva_document_update(d, 0);
    const Frame incremental = capture(d);

    const Frame fresh = build(kHtml, kCss, [&](weva_document_t f) {
        const weva_element_t e = weva_document_query(f, "#a");
        weva_element_set_attribute(f, e, attr_name, attr_value);
    });
    if (incremental != fresh) {
        std::printf("  incremental mismatch [%s]: %s\n", label, incremental.diff(fresh).c_str());
    }
    CHECK(incremental == fresh);
    CHECK(!incremental.draws.empty());
    weva_document_destroy(d);
}

// Mutates `selector` and checks the result against the same document built
// from nothing, with a stylesheet of the caller's choosing.
void check_with_sheet(const char* label, const char* html, const char* css, const char* selector,
                      const char* attr, const char* value) {
    weva_config c = config();
    weva_document_t d = weva_document_create(&c);
    weva_document_add_css(d, css, std::strlen(css));
    weva_document_load_html(d, html, std::strlen(html));
    weva_document_update(d, 0);
    const weva_element_t e = weva_document_query(d, selector);
    CHECK(e != WEVA_ELEMENT_NONE);
    weva_element_set_attribute(d, e, attr, value);
    weva_document_update(d, 0);
    const Frame got = capture(d);

    const Frame want = build(html, css, [&](weva_document_t f) {
        weva_element_set_attribute(f, weva_document_query(f, selector), attr, value);
    });
    if (got != want) std::printf("  reach mismatch [%s]: %s\n", label, got.diff(want).c_str());
    CHECK(got == want);
    CHECK(!got.draws.empty());
    weva_document_destroy(d);
}

}   // namespace

// What only paint reads, a hover underline above all, repaints one element.
void test_paint_only_properties() {
    const char* const rules[] = {
        "text-decoration:underline", "text-decoration-color:red", "text-decoration-style:wavy", "text-decoration-thickness:4px",
        "mask:linear-gradient(#000,transparent)", "mask-image:linear-gradient(#000,transparent)", "mask-size:50% 50%",
        "border-image-source:linear-gradient(red,blue)", "border-image-slice:20%", "border-image-width:1px",
        "background:linear-gradient(red,blue) text", "background-clip:text",
    };
    const char* const html = "<p id=a><u>one</u> two</p><p>three</p>";
    for (const char* rule : rules) {
        const std::string css = "p{border:4px solid red;background:#ccc}u{color:#00f}"
                                "p{mask-image:linear-gradient(#000,#0008);border-image:linear-gradient(#0f0,#00f) 1}.on,.on u{" +
                                std::string(rule) + "}";
        check_with_sheet(rule, html, css.c_str(), "#a", "class", "on");
        weva_config c = config();
        const auto d = weva_document_create(&c);
        weva_document_add_css(d, css.c_str(), css.size());
        weva_document_load_html(d, html, std::strlen(html));
        weva_document_update(d, 0);
        weva_element_set_attribute(d, weva_document_query(d, "#a"), "class", "on");
        weva_document_update(d, 0);
        weva_element_change changes[8];
        const size_t count = weva_document_changed_elements(d, changes, 8);
        bool paint_only = count > 0 && count <= 8;
        for (size_t i = 0; paint_only && i < count; ++i) paint_only = changes[i].kind == WEVA_CHANGE_PAINT;
        CHECK(paint_only);
        if (!paint_only) std::printf("     %s: %zu changes\n", rule, count);
        weva_document_destroy(d);
    }
}

void test_abi_incremental_generated_attr() {
    const char* html = "<div id=a data-badge=3 data-w=20>chip</div><div id=b data-badge=3>next</div>";
    const char* const sheets[] = {
        "#a::after{content:attr(data-badge)}",
        "#a{--n:attr(data-badge)} #a::after{content:'[' var(--n) ']'}",
        "#a::after{content:'';display:block;height:9px;background:red;width:attr(data-w px)}",
    };
    for (const char* css : sheets) {
        check_with_sheet(css, html, css, "#a", "data-badge", "433");
        check_with_sheet(css, html, css, "#a", "data-badge", nullptr);
        check_with_sheet(css, html, css, "#a", "data-w", "50");
    }
    // The same through a binding: the counter in a bound attribute.
    IncrementalBindingData data;
    data.values["n"] = "3";
    weva_binding_source source{&data, &IncrementalBindingData::read, &IncrementalBindingData::count};
    const char* bound = "<div id=a data-badge='{{n}}'>chip</div>";
    const auto cfg = config();
    const auto doc = weva_document_create(&cfg);
    weva_document_add_css(doc, sheets[0], std::strlen(sheets[0]));
    weva_document_set_binding_source(doc, &source);
    weva_document_load_html(doc, bound, std::strlen(bound));
    weva_document_refresh_bindings(doc);
    weva_document_update(doc, 0);
    const Frame before = capture(doc);
    data.values["n"] = "433";
    weva_document_refresh_bindings(doc);
    weva_document_update(doc, 0);
    CHECK(!same_geometry(before, capture(doc)));
    weva_document_destroy(doc);
}

// `:nth-last-child(n of S)` counts from the end, so what a change to one
// element moves is the match of a sibling BEFORE it.
void test_abi_incremental_rank_from_the_end() {
    const char* html = "<main>"
        "<div class='slot filled' id=a data-on><b>1</b></div>"
        "<div class='slot filled' id=b data-on><b>2</b></div>"
        "<div class='slot filled' id=c data-on><b>3</b></div>"
        "<input type=checkbox class=box checked><input type=checkbox class=box id=check checked>"
        "</main><footer><i>x</i><i>y</i><img src=a.png><img src=b.png></footer>";
    const std::string base = "html,body{margin:0}.slot{width:40px;height:20px}img + img{margin:1px}.box{display:block;margin:0;width:20px;height:20px}";
    const char* const rules[] = {
        ".slot:nth-last-child(1 of .filled){background:red}",
        ".slot:nth-last-child(1 of .filled) b{color:red}",
        ".slot:is(:nth-last-child(1 of .filled)){background:red}",
        ".slot:not(:nth-last-child(1 of [data-on])){background:red}",
        ".slot:nth-last-child(2 of :hover, .slot:not(:hover)){background:red}",
        ".slot:nth-last-child(1 of .slot:not(:hover)){background:red}",
        ".box:nth-last-child(1 of :checked){outline:3px solid red}",
        "@scope (.slot:nth-last-child(1 of .filled)){b{color:red}}",
    };
    for (const char* rule : rules) {
        const std::string css = base + rule;
        const auto cfg = config();
        const auto d = weva_document_create(&cfg);
        weva_document_set_css(d, css.data(), css.size());
        weva_document_load_html(d, html, std::strlen(html));
        weva_document_update(d, 0);
        const auto last = weva_document_query(d, "#c");
        const Frame start = capture(d);
        bool moved = false;
        for (int step = 0; step < 6; ++step) {
            switch (step) {
                case 0: weva_element_set_attribute(d, last, "class", "slot"); break;
                case 1: weva_element_set_attribute(d, last, "class", "slot filled"); break;
                case 2: weva_element_set_attribute(d, last, "data-on", nullptr); break;
                case 3: weva_document_set_pointer(d, 5, 50, 0); break;
                case 4: weva_document_set_pointer(d, 5, 90, 1); break;
                case 5: weva_document_set_pointer(d, 5, 90, 0); break;   // unchecks #check
            }
            weva_document_update(d, 0);
            const Frame got = capture(d);
            weva_document_set_css(d, css.data(), css.size());
            weva_document_update(d, 0);
            const Frame want = capture(d);
            moved = moved || want != start;
            CHECK(got == want);
            if (got != want) std::printf("     %s, step %d: %s\n", rule, step, got.diff(want).c_str());
        }
        CHECK(moved);
        // What nothing counts stays a one-element change. (An @scope takes
        // every class change for one that may move its root.)
        const auto restyled = [&](const char* selector, const char* attribute, const char* value) {
            weva_stats before{}, after{};
            weva_document_stats(d, &before);
            weva_element_set_attribute(d, weva_document_query(d, selector), attribute, value);
            weva_document_update(d, 0);
            weva_document_stats(d, &after);
            return after.cascade_elements - before.cascade_elements;
        };
        CHECK(*rule == '@' || restyled("i", "class", "other") == 1);
        CHECK(restyled("img", "src", "c.png") == 1);
        weva_document_destroy(d);
    }
}

void test_abi_display_change_preserves_descendant_inputs() {
    std::string html = "<section id=panel><div id=child></div><div class=inner><div id=deep></div></div>";
    for (int i = 0; i < 250; ++i) html += "<div class=row></div>";
    html += "</section>";
    const char* css = "html,body{margin:0}.hidden{display:none}.row,#child,#deep{height:2px;background:#123}"
                      ".changed{background:#f70!important}.inner{display:block}#deep{transition:background-color .2s}";
    const auto cfg = config();
    const auto doc = weva_document_create(&cfg);
    weva_document_set_css(doc, css, std::strlen(css));
    weva_document_load_html(doc, html.data(), html.size());
    CHECK(weva_document_update(doc, 0) == WEVA_OK);
    for (const char* classes : {"hidden", "", "hidden", ""}) {
        weva_stats before{}, after{};
        weva_document_stats(doc, &before);
        weva_element_set_attribute(doc, weva_document_query(doc, "#panel"), "class", classes);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
        weva_document_stats(doc, &after);
        CHECK(after.cascade_elements - before.cascade_elements < 8);
        const auto expected = build(html.c_str(), css, [&](weva_document_t control) {
            weva_element_set_attribute(control, weva_document_query(control, "#panel"), "class", classes);
        });
        CHECK(capture(doc) == expected);
    }
    // A local parent mutation must not hide a simultaneous descendant change
    // when their invalidation roots are folded together.
    weva_element_set_attribute(doc, weva_document_query(doc, "#panel"), "class", "hidden");
    weva_element_set_attribute(doc, weva_document_query(doc, "#child"), "class", "changed");
    CHECK(weva_document_update(doc, 0) == WEVA_OK);
    weva_element_set_attribute(doc, weva_document_query(doc, "#panel"), "class", "");
    CHECK(weva_document_update(doc, 0) == WEVA_OK);
    CHECK(capture(doc) == build(html.c_str(), css, [](weva_document_t control) {
        weva_element_set_attribute(control, weva_document_query(control, "#child"), "class", "changed");
    }));
    // Visibility cache updates must reach the grandchild even without restyling
    // it, or its later color change incorrectly suppresses this transition.
    weva_element_set_attribute(doc, weva_document_query(doc, "#deep"), "class", "changed");
    CHECK(weva_document_update(doc, .1) == WEVA_OK);
    const auto midway = capture(doc);
    CHECK(weva_document_update(doc, .2) == WEVA_OK);
    CHECK(midway != capture(doc));
    weva_document_destroy(doc);
}

void test_abi_focus_change_scopes_selector_reach() {
    std::string html = "<section id=group class=group><button id=button></button><div class=status></div></section>"
                       "<div class=after></div><aside>";
    for (int i = 0; i < 250; ++i) html += "<div class=row></div>";
    html += "</aside>";
    const std::string base =
        "html,body{margin:0}.group{height:50px}#group.hidden{display:none}"
        "button{width:40px;height:20px}.status,.after,.row{height:5px;background:#123}"
        "button:focus{background:#f70}";
    for (const char* reach : {
        "", ".group:focus-within .status{background:#f80}",
        ".group:focus-within + .after{background:#a8f}",
        "body:focus-within .row{background:#f80}",
        "body:has(button:focus) .row{background:#4f8}",
        ".group:not(:focus-within) + .after{background:#8af}"}) {
        const std::string css = base + reach;
        const auto cfg = config();
        const auto doc = weva_document_create(&cfg);
        CHECK(weva_document_add_css(doc, css.data(), css.size()) == WEVA_OK);
        CHECK(weva_document_load_html(doc, html.data(), html.size()) == WEVA_OK);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
        weva_stats before{}, after{};
        weva_document_stats(doc, &before);
        CHECK(weva_document_set_focus(doc, weva_document_query(doc, "#button")) == WEVA_OK);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
        weva_document_stats(doc, &after);
        const auto focused = build(html.c_str(), css.c_str(), [](weva_document_t control) {
            weva_document_set_focus(control, weva_document_query(control, "#button"));
        });
        CHECK(capture(doc) == focused);
        // A local focus rule must not visit the 250 unrelated rows. Root and
        // relational rules deliberately retain their broader reach.
        if (std::strlen(reach) == 0)
            CHECK(after.cascade_elements - before.cascade_elements < 32);
        before = after;
        CHECK(weva_element_set_attribute(doc, weva_document_query(doc, "#group"), "class", "group hidden") == WEVA_OK);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
        weva_document_stats(doc, &after);
        CHECK(weva_document_focus(doc) == WEVA_ELEMENT_NONE);
        const auto blurred = build(html.c_str(), css.c_str(), [](weva_document_t control) {
            weva_element_set_attribute(control, weva_document_query(control, "#group"), "class", "group hidden");
        });
        CHECK(capture(doc) == blurred);
        if (std::strlen(reach) == 0)
            CHECK(after.cascade_elements - before.cascade_elements < 32);
        weva_document_destroy(doc);
    }
}

void test_abi_transparent_subtrees_defer_paint() {
    const char* html = "<div id=group><button id=child></button><div id=fixed></div></div>";
    const char* css =
        "html,body{margin:0;background:transparent}"
        "#group{opacity:0;width:173px;height:113px;background:linear-gradient(123deg,#314859,#a37c42);"
        "border-radius:12px;box-shadow:0 4px 9px #777}"
        "#child{opacity:1;width:80px;height:40px;background:#fa3;border:0;padding:0}"
        "#fixed{position:fixed;left:210px;top:20px;width:30px;height:30px;background:#63f}";
    const auto cfg = config();
    const auto doc = weva_document_create(&cfg);
    CHECK(weva_document_add_css(doc, css, std::strlen(css)) == WEVA_OK);
    CHECK(weva_document_load_html(doc, html, std::strlen(html)) == WEVA_OK);
    CHECK(weva_document_update(doc, 0) == WEVA_OK);
    CHECK(capture(doc).draws.empty());
    weva_stats stats{};
    weva_document_stats(doc, &stats);
    CHECK(stats.texture_cache_misses == 0);
    const auto group = weva_document_query(doc, "#group");
    const auto child = weva_document_query(doc, "#child");
    CHECK(weva_document_element_at(doc, 10, 10) == child);
    for (const char* opacity : {"opacity:1", "opacity:0", "opacity:.5", "opacity:0", "opacity:1"}) {
        CHECK(weva_element_set_attribute(doc, group, "style", opacity) == WEVA_OK);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
        const Frame actual = capture(doc);
        const Frame fresh = build(html, css, [&](weva_document_t control) {
            weva_element_set_attribute(control, weva_document_query(control, "#group"), "style", opacity);
        });
        CHECK(actual == fresh);
        if (std::strcmp(opacity, "opacity:0") == 0) CHECK(actual.draws.empty());
        else CHECK(!actual.draws.empty());
    }
    weva_document_destroy(doc);
}

// How far an attribute change is allowed to reach.
//
// A restyle confined to the touched element's subtree is only sound while no
// selector can carry the change further. Two kinds can, and each gets a sheet
// here that would leave a visibly stale document if the scope were wrong: a
// sibling combinator, which reaches the elements AFTER the one that changed,
// and :has(), which lets a descendant decide an ancestor's match and so puts
// the whole document back in play.
void test_abi_incremental_selector_reach() {
    // A class used only on a selector's subject need not restyle descendants
    // unless its computed inherited inputs changed. Nested selectors, scope
    // boundaries, sibling filters and class attributes remain observable.
    const char* class_cases[] = {
        ".quiet{background:red}",
        ".quiet span{color:red}",
        ":is(.quiet) span{color:red}",
        "[class~='quiet'] span{color:red}",
        ".quiet + #other span{color:red}",
        "body:has(.quiet) #other{color:red}",
        "@scope (.quiet){span{color:red}}",
        ".quiet{color:red}",
        ".quiet{--tone:red}span{color:var(--tone,blue)}",
        ":nth-child(1 of .quiet) span{color:red}",
    };
    for (size_t scenario=0; scenario<sizeof(class_cases)/sizeof(*class_cases); ++scenario) {
        const std::string css=std::string(".panel{padding:4px}.panel span{font-size:12px}")+class_cases[scenario];
        const char* markup="<div id=panel class=panel><span>first</span><span>second</span></div>"
            "<div id=other class=panel><span>third</span></div>";
        const auto cfg=config();
        const auto doc=weva_document_create(&cfg);
        weva_document_set_css(doc,css.data(),css.size());
        weva_document_load_html(doc,markup,std::strlen(markup));
        CHECK(weva_document_update(doc,0)==WEVA_OK);
        for (const char* classes : {"panel quiet", "panel", "quiet panel quiet", "panel"}) {
            weva_stats before{},after{};
            weva_document_stats(doc,&before);
            weva_element_set_attribute(doc,weva_document_query(doc,"#panel"),"class",classes);
            weva_element_set_attribute(doc,weva_document_query(doc,"#other"),"class",classes);
            CHECK(weva_document_update(doc,0)==WEVA_OK);
            weva_document_stats(doc,&after);
            if (scenario==0) CHECK(after.cascade_elements-before.cascade_elements==2);
            const Frame actual=capture(doc);
            CHECK(weva_document_set_css(doc,css.data(),css.size())==WEVA_OK);
            CHECK(weva_document_update(doc,0)==WEVA_OK);
            const Frame expected=capture(doc);
            if (actual!=expected) std::printf("class scope %zu %s: %s\n",scenario,classes,actual.diff(expected).c_str());
            CHECK(actual==expected);
        }
        weva_document_destroy(doc);
    }
    const char* html =
        "<div id=wrap>"
        "<p id=one>One</p><p id=two>Two</p><p id=three>Three</p>"
        "<div id=host><span id=inner>Inner</span></div>"
        "</div>";

    // ---- `+` and `~`: changing `one` restyles what comes after it
    {
        const char* css =
            "p { background: #222; color: #ddd; padding: 3px }"
            ".mark + p { background: #b30 }"
            ".mark ~ p { color: #ff0 }";
        check_with_sheet("adjacent sibling", html, css, "#one", "class", "mark");
        check_with_sheet("sibling from middle", html, css, "#two", "class", "mark");
    }

    // ---- :has(): changing a descendant restyles its ancestor
    {
        const char* css =
            "div { padding: 4px; background: #123 }"
            "span { background: #345; color: #eee }"
            "#wrap:has(.lit) { background: #703 }"
            "div:has(> .lit) { padding: 20px }";
        check_with_sheet("has, from a descendant", html, css, "#inner", "class", "lit");
    }

    // ---- both at once, and a change deep in the tree
    {
        const char* css =
            "p { padding: 2px } span { padding: 1px }"
            ".on + p { background: #0a0 }"
            "#wrap:has(.on) { border: 3px solid #f0f }";
        check_with_sheet("sibling and has together", html, css, "#three", "class", "on");
        check_with_sheet("deep element", html, css, "#inner", "class", "on");
    }

    // ---- several elements touched before one update
    {
        const char* css =
            "p { background: #222; color: #ddd }"
            ".a { background: #900 } .b { color: #0f0 }"
            ".a + p { padding: 9px }";
        weva_config c = config();
        weva_document_t d = weva_document_create(&c);
        weva_document_add_css(d, css, std::strlen(css));
        weva_document_load_html(d, html, std::strlen(html));
        weva_document_update(d, 0);
        weva_element_set_attribute(d, weva_document_query(d, "#one"), "class", "a");
        weva_element_set_attribute(d, weva_document_query(d, "#three"), "class", "b");
        weva_document_update(d, 0);
        const Frame got = capture(d);

        const Frame want = build(html, css, [&](weva_document_t f) {
            weva_element_set_attribute(f, weva_document_query(f, "#one"), "class", "a");
            weva_element_set_attribute(f, weva_document_query(f, "#three"), "class", "b");
        });
        if (got != want) std::printf("  multi mismatch: %s\n", got.diff(want).c_str());
        CHECK(got == want);
        weva_document_destroy(d);
    }
}

void test_abi_incremental_matches_fresh() {
    // ---- an update that changes nothing publishes the same frame
    {
        weva_config c = config();
        weva_document_t d = weva_document_create(&c);
        weva_document_add_css(d, kCss, std::strlen(kCss));
        weva_document_load_html(d, kHtml, std::strlen(kHtml));
        weva_document_update(d, 0);
        const Frame first = capture(d);
        CHECK(!first.draws.empty());
        // Three more updates with nothing touched. The draw list must still be
        // there and still be right -- an early return that dropped it would
        // leave a host with an empty frame.
        for (int i = 0; i < 3; ++i) weva_document_update(d, 0);
        CHECK(capture(d) == first);
        weva_document_destroy(d);
    }

    // ---- setting an attribute to a value that changes no style
    {
        weva_config c = config();
        weva_document_t d = weva_document_create(&c);
        weva_document_add_css(d, kCss, std::strlen(kCss));
        weva_document_load_html(d, kHtml, std::strlen(kHtml));
        weva_document_update(d, 0);
        const Frame before = capture(d);
        const weva_element_t a = weva_document_query(d, "#a");
        // `data-x` matches no selector, so nothing about the document differs.
        weva_element_set_attribute(d, a, "data-x", "1");
        weva_document_update(d, 0);
        CHECK(capture(d) == before);
        weva_document_destroy(d);
    }

    // ---- paint-only: a background that no layout reads
    check_mutation("paint", "class", "card hot");
    // ---- layout: a width, which moves everything after it
    check_mutation("layout", "class", "card wide");
    // ---- boxes: display:none removes the box and its subtree
    check_mutation("boxes", "class", "card gone");
    // ---- back again, from the tier that removed the boxes
    check_mutation("restored", "class", "card");
    // ---- an id change, which restyles through a different selector
    check_mutation("identity", "id", "c");

    // ---- a sequence, so each tier follows a different predecessor
    {
        weva_config c = config();
        weva_document_t d = weva_document_create(&c);
        weva_document_add_css(d, kCss, std::strlen(kCss));
        weva_document_load_html(d, kHtml, std::strlen(kHtml));
        weva_document_update(d, 0);
        const weva_element_t a = weva_document_query(d, "#a");
        const char* sequence[] = {"card hot", "card wide", "card gone", "card hot", "card"};
        for (const char* value : sequence) {
            weva_element_set_attribute(d, a, "class", value);
            weva_document_update(d, 0);
            const Frame got = capture(d);
            const Frame want = build(kHtml, kCss, [&](weva_document_t f) {
                weva_element_set_attribute(f, weva_document_query(f, "#a"), "class", value);
            });
            if (got != want) {
                std::printf("  sequence mismatch [%s]: %s\n", value, got.diff(want).c_str());
            }
            CHECK(got == want);
        }
        weva_document_destroy(d);
    }

    // ---- a resized viewport, which no computed style mentions
    {
        weva_config c = config();
        weva_document_t d = weva_document_create(&c);
        weva_document_add_css(d, kCss, std::strlen(kCss));
        weva_document_load_html(d, kHtml, std::strlen(kHtml));
        weva_document_update(d, 0);
        weva_document_set_viewport(d, 250, 500);
        weva_document_update(d, 0);
        const Frame got = capture(d);

        weva_config c2 = config(250, 500);
        weva_document_t f = weva_document_create(&c2);
        weva_document_add_css(f, kCss, std::strlen(kCss));
        weva_document_load_html(f, kHtml, std::strlen(kHtml));
        weva_document_update(f, 0);
        if (!(got == capture(f))) {
            std::printf("  viewport mismatch: %s\n", got.diff(capture(f)).c_str());
        }
        CHECK(got == capture(f));
        weva_document_destroy(f);
        weva_document_destroy(d);
    }

    // ---- viewport-relative font sizes on empty boxes: text layout can hide
    // a stale font-size memo by querying it with another parent-size key.
    for (const char* form : {"10vw", "10vh", "10vmin", "10vmax", "10dvw", "10svh",
                             "calc(1em + 2vw)", "clamp(8px, 10vw, 40px)"}) {
        const char* html = "<div id=sample></div>";
        const std::string css = std::string("html,body{margin:0;font-size:16px}#sample{") +
            "display:block;width:1em;height:1em;background:#09f;font-size:" + form + "}";
        weva_config initial = config(100, 200);
        weva_document_t resized = weva_document_create(&initial);
        CHECK(weva_document_add_css(resized, css.data(), css.size()) == WEVA_OK);
        CHECK(weva_document_load_html(resized, html, std::strlen(html)) == WEVA_OK);
        CHECK(weva_document_update(resized, 0) == WEVA_OK);
        const int sizes[][2] = {{200,200}, {200,400}, {400,200}, {100,200}};
        for (const auto& size : sizes) {
            weva_document_set_viewport(resized, size[0], size[1]);
            CHECK(weva_document_update(resized, 0) == WEVA_OK);
            weva_config target = config(size[0], size[1]);
            weva_document_t fresh = weva_document_create(&target);
            CHECK(weva_document_add_css(fresh, css.data(), css.size()) == WEVA_OK);
            CHECK(weva_document_load_html(fresh, html, std::strlen(html)) == WEVA_OK);
            CHECK(weva_document_update(fresh, 0) == WEVA_OK);
            double x, y, width, height, fx, fy, fw, fh;
            CHECK(weva_element_bounds(resized, weva_document_query(resized, "#sample"),
                                      &x, &y, &width, &height) == WEVA_OK);
            CHECK(weva_element_bounds(fresh, weva_document_query(fresh, "#sample"),
                                      &fx, &fy, &fw, &fh) == WEVA_OK);
            CHECK(x == fx && y == fy && width == fw && height == fh);
            const Frame actual = capture(resized), expected = capture(fresh);
            if (actual != expected)
                std::printf("  viewport font [%s, %dx%d]: %s\n", form, size[0], size[1],
                            actual.diff(expected).c_str());
            CHECK(actual == expected);
            CHECK(weva_document_update(resized, 0) == WEVA_OK);
            CHECK(capture(resized) == expected);
            weva_document_destroy(fresh);
        }
        weva_document_destroy(resized);
    }

    // ---- computed font inheritance, including equal raw strings with
    // different bases. Check authored dimensions as well as fresh parity.
    for (const char* display : {"block", "contents"}) {
        const char* html = "<div id=base><div id=a><div id=b><div id=sample></div></div></div></div>";
        const std::string css = std::string("html,body{margin:0;font-size:16px}") +
            "#base{font-size:16px}#a{font-size:2em;display:" + display + "}#b{font-size:2em}"
            "#sample{width:1em;height:1em;background:#09f}"
            "#b.inherit{font-size:inherit!important}#b.unset{font-size:unset}"
            "#b.initial{font-size:initial}#b.empty{font-size:var(--missing)}"
            "#b.relative{font-size:150%}#sample::before{content:'';display:block;"
            "width:0.5em;height:0.5em;background:#f80}";
        auto make = [&]() {
            weva_config c = config();
            auto d = weva_document_create(&c);
            CHECK(weva_document_add_css(d, css.data(), css.size()) == WEVA_OK);
            CHECK(weva_document_load_html(d, html, std::strlen(html)) == WEVA_OK);
            return d;
        };
        auto live = make();
        CHECK(weva_document_update(live, 0) == WEVA_OK);
        for (int base_px : {16, 20, 12, 16}) {
            for (const char* mode : {"inherit", "", "unset", "initial", "empty", "relative", ""}) {
                auto fresh = make();
                const std::string base_style = "font-size:" + std::to_string(base_px) + "px";
                for (auto d : {live, fresh}) {
                    CHECK(weva_element_set_attribute(d, weva_document_query(d, "#base"),
                                                      "style", base_style.c_str()) == WEVA_OK);
                    CHECK(weva_element_set_attribute(d, weva_document_query(d, "#b"), "class", mode) == WEVA_OK);
                    CHECK(weva_document_update(d, 0) == WEVA_OK);
                }
                const double expected = std::strcmp(mode, "initial") == 0 ? 16 :
                    std::strcmp(mode, "relative") == 0 ? base_px * 3 :
                    *mode ? base_px * 2 : base_px * 4;
                double x, y, w, h;
                CHECK(weva_element_bounds(live, weva_document_query(live, "#sample"), &x, &y, &w, &h) == WEVA_OK);
                if (w != expected || h != expected)
                    std::printf("  inherited font [%s,%d,%s]: %.9g x %.9g expected %.9g\n",
                                display, base_px, mode, w, h, expected);
                CHECK(w == expected && h == expected);
                const Frame actual = capture(live), control = capture(fresh);
                if (actual != control) std::printf("  inherited font frame: %s\n", actual.diff(control).c_str());
                CHECK(actual == control);
                CHECK(!actual.draws.empty());
                CHECK(weva_document_update(live, 0) == WEVA_OK);
                CHECK(capture(live) == control);
                weva_document_destroy(fresh);
            }
        }
        weva_document_destroy(live);
    }

    // ---- a second document loaded into the same handle
    {
        weva_config c = config();
        weva_document_t d = weva_document_create(&c);
        weva_document_add_css(d, kCss, std::strlen(kCss));
        weva_document_load_html(d, kHtml, std::strlen(kHtml));
        weva_document_update(d, 0);

        const char* other = "<div class=card>Only this</div>";
        weva_document_load_html(d, other, std::strlen(other));
        weva_document_update(d, 0);
        const Frame got = capture(d);
        // This document has painted text the control never has, so only the
        // geometry is comparable. What it proves is the thing that matters:
        // not one box of the replaced document survives.
        const Frame want = build(other, kCss, [](weva_document_t) {});
        if (!same_geometry(got, want)) std::printf("  reload mismatch: %s\n", got.diff(want).c_str());
        CHECK(same_geometry(got, want));
        weva_document_destroy(d);
    }
}


// Alternate changes on different branches and compare EVERY frame with a
// forced rebuild. This catches stale command ranges after preceding siblings
// gain/lose draws, freed texture handles, ancestor effects and arena growth.
void test_abi_incremental_subtree_sequences() {
    const char* html =
        "<div id=wrap><div id=a><span>Alpha beta gamma delta</span></div>"
        "<div id=b><span>Beta alpha gamma delta</span></div>"
        "<div id=c><span>Gamma delta beta alpha</span></div></div>"
        "<div id=tail>Outside the changed subtree</div>";
    const char* css =
        "#wrap { width:330px; padding:5px; background:#123; }"
        "#a,#b,#c { width:180px; height:60px; box-sizing:border-box; overflow:hidden;"
        " padding:4px; border:1px solid #369; border-radius:7px;"
        " background:linear-gradient(90deg,#234,#567); box-shadow:0 1px 4px #345; }"
        "#tail { background:#abc; padding:5px; }";
    struct Mutation { const char* selector; const char* style; };
    const Mutation steps[] = {
        {"#a", "padding:12px"}, {"#b", "background:#af4"},
        {"#a", "padding:7px"}, {"#c", "background:none;box-shadow:none;border:0"},
        {"#wrap", "opacity:.4"}, {"#b", "border-radius:20px"},
        {"#b", "border-radius:calc(10% + 1em) / calc(20% + 2px)"},
        {"#b", "border-radius:calc(10% + 1em) / calc(20% + 2px);width:220px;height:90px"},
        {"#b", "border-radius:calc(10% + 1em) / calc(20% + 2px);font-size:20px"},
        {"#b", "border-top-left-radius:12px\t8px;border-top-right-radius:10%\n20%"},
        {"#b", "border-radius:0"}, {"#b", "border-radius:20px"},
        {"#b", "border:8px outset currentColor;color:rgba(0,0,0,.5)"},
        {"#b", "border:8px inset currentColor;color:#767676;border-radius:12px"},
        {"#b", "border:8px solid;border-color:red green blue transparent;border-radius:12px"},
        {"#b", "border:8px solid;border-color:red green blue yellow;border-left-width:17px"},
        {"#b", "border:8px outset;border-top-style:solid;border-right-style:none"},
        {"#b", "border:8px outset currentColor"}, {"#wrap", "color:#0000ff"},
        {"#b", "border:0"}, {"#b", ""}, {"#wrap", ""},
        {"#a", "padding:4px;font-size:20px"}, {"#wrap", "opacity:.8;clip-path:inset(3px)"},
        {"#a", "padding:9px;font-size:14px"}, {"#wrap", ""},
        {"#wrap", "line-height:150%;font-size:20px"}, {"#a span", "font-size:10px"},
        {"#a span", "font-size:10px;line-height:150%"},
        {"#a span", "font-size:10px;line-height:inherit"},
        {"#wrap", "line-height:150%;font-size:24px"},
        {"#wrap", "line-height:calc(1 + .5);font-size:24px"},
        {"#a span", "font-size:10px;line-height:unset"},
        {"#wrap", "line-height:calc(1em + 50% + 2px);font-size:20px"},
        {"#a span", ""}, {"#wrap", ""},
        {"#c", "background:linear-gradient(90deg,#234,#567)"},
        {"#a", "height:auto;width:100px"}, {"#a", ""},
        {"#wrap", "display:flex;width:200px"}, {"#a", "padding:18px"},
        {"#wrap", "display:grid;grid-template-columns:1fr 1fr"}, {"#a", "width:230px"},
        {"#a", "padding:0;height:auto"}, {"#a span", "display:block;height:10px;margin:17px 0 13px"},
        {"#wrap", "display:flex;flex-direction:column"},
        {"#a span", "display:block;height:10px;margin:-7px 0 23px"},
        {"#a", "height:20px;padding:0"}, {"#wrap", "display:block"},
        {"#wrap", "display:grid;grid-template-columns:1fr 1fr"},
        {"#a span", ""}, {"#a", ""},
        {"#wrap", ""}, {"#b", "transform:translate(7px,3px)"},
        {"#b", "background:blue;filter:blur(2px)"}, {"#b", ""},
        {"#wrap", "color:red"}, {"#a", "padding:4px"},
        {"#b", "backdrop-filter:blur(3px) brightness(.6)"}, {"#a", "background:green"},
        {"#b", "backdrop-filter:blur(1px) brightness(.8)"}, {"#a", "background:blue"},
        {"#wrap", "display:flex"}, {"#a", "display:inline-flex;width:180px"},
        {"#a span", "padding-left:2px"}, {"#a span", "padding-left:3px"},
        {"#wrap", "position:relative;left:7px;top:9px"},
        {"#b", "position:absolute;right:0;bottom:0;width:60px;height:30px"},
        {"#a", "padding:12px"}, {"#a", "padding:8px"},
        {"#wrap", "position:fixed;left:15%;top:10%;height:200px"},
        {"#a", "padding:6px"}, {"#a", "padding:4px"},
        {"#a span", "anchor-name:--text"},
        {"#b", "position:fixed;left:anchor(--text right);top:anchor(--text bottom)"},
        {"#a", "padding:12px"}, {"#a span", ""},
        {"#a", "padding:6px"}, {"#b", "position:sticky;top:0"},
        {"#a", "padding:9px"}, {"#b", "float:left"},
        {"#a", "padding:4px"}, {"#b", ""}, {"#wrap", ""},
    };
    const weva_config cfg = config();
    weva_document_t live = weva_document_create(&cfg);
    weva_document_t full = weva_document_create(&cfg);
    for (weva_document_t doc : {live, full}) {
        CHECK(weva_document_add_css(doc, css, std::strlen(css)) == WEVA_OK);
        CHECK(weva_document_load_html(doc, html, std::strlen(html)) == WEVA_OK);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
    }
    std::map<std::string, std::string> attributes;
    for (int repeat = 0; repeat < 3; ++repeat) {
        for (const Mutation& step : steps) {
            attributes[step.selector] = step.style;
            weva_element_set_attribute(live, weva_document_query(live, step.selector), "style", step.style);
            weva_document_load_html(full, html, std::strlen(html));
            for (const auto& attr : attributes)
                weva_element_set_attribute(full, weva_document_query(full, attr.first.c_str()),
                                           "style", attr.second.c_str());
            CHECK(weva_document_update(live, 0) == WEVA_OK);
            CHECK(weva_document_update(full, 0) == WEVA_OK);
            const Frame a = capture(live), b = capture(full);
            if (a != b) std::printf("  subtree sequence %d %s %s: %s\n", repeat,
                                    step.selector, step.style, a.diff(b).c_str());
            CHECK(a == b);
            double lw=0, lh=0, fw=0, fh=0;
            weva_document_content_size(live, &lw, &lh);
            weva_document_content_size(full, &fw, &fh);
            CHECK(lw == fw && lh == fh);
        }
    }
    weva_document_destroy(live);
    weva_document_destroy(full);
}


static void check_retained_grid_paint(const char* overflow) {
    const std::string css =
        "*{box-sizing:border-box}html,body{margin:0}"
        "#app{display:flex;flex-direction:column;width:400px;height:300px;padding:6px;gap:7px}"
        "#live{width:50px;height:24px;background:#abc}#footer{height:10px;flex:none}"
        "#wrap{flex:1;min-height:0;padding:4px;overflow:hidden;border-radius:9px;background:#123}"
        "#grid{display:grid;grid-template-columns:repeat(4,1fr);gap:3px}"
        ".cell{height:35px;background:linear-gradient(90deg,#456,#acf);border-radius:5px}"
        ".cell span{font-size:11px;color:white}" + std::string("#wrap{") + overflow + "}";
    // Real subtrees on both siblings exercise retained-boundary bookkeeping
    // when the replacement wrapper receives a recycled former sibling ID.
    std::string html = "<div id=app><div id=live><div style='width:1px;height:1px'></div></div><div id=wrap><div id=grid>";
    for (int i = 0; i < 48; ++i)
        html += "<div class=cell id=c" + std::to_string(i) + "><span>cell</span></div>";
    html += "</div></div><div id=footer><div style='width:1px;height:1px'></div></div></div>";
    const auto cfg = config();
    auto live = weva_document_create(&cfg), full = weva_document_create(&cfg);
    for (auto doc : {live, full}) {
        CHECK(weva_document_add_css(doc, css.data(), css.size()) == WEVA_OK);
        CHECK(weva_document_load_html(doc, html.data(), html.size()) == WEVA_OK);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
    }
    const auto cell_geometry = [](weva_document_t doc) -> uintptr_t {
        // The first textured draw is the first cell's gradient: preceding
        // boxes have only solid fills. This also identifies it after rotation.
        size_t count = 0;
        const auto* draws = weva_document_draws(doc, &count);
        for (size_t i = 0; i < count; ++i) {
            const auto& d = draws[i];
            if (d.texture_id && d.vertex_count) return reinterpret_cast<uintptr_t>(d.vertices);
        }
        return 0;
    };
    struct Mutation { const char* selector; const char* style; };
    const Mutation changes[] = {
        {"#live", "width:100px"}, {"#live", "width:80px;background:none"},
        {"#live", "width:120px;background:#abc"},
        // Footer changes only the grid's incoming clip; header changes also
        // move its origin. Fractions exercise curved clips within a scissor.
        {"#footer", "height:10.125px"}, {"#footer", "height:31px"},
        {"#live", "height:40px"}, {"#live", "height:24px"},
        {"#wrap", "opacity:.6;filter:sepia(.3)"},
        {"#wrap", "transform:translate(.25px,.5px);clip-path:inset(2px round 4px)"},
        {"#c0", "background:#fa3"}, {"#grid", "color:red"},
        {"#wrap", ""}, {"#footer", ""}, {"#c0", ""}, {"#grid", ""}
    };
    for (int repeat = 0; repeat < 2; ++repeat) {
        for (size_t step = 0; step < sizeof(changes)/sizeof(changes[0]); ++step) {
            const uintptr_t previous = cell_geometry(live);
            CHECK(previous != 0);
            for (auto doc : {live, full}) {
                const auto& change = changes[step];
                CHECK(weva_element_set_attribute(doc, weva_document_query(doc, change.selector),
                                                 "style", change.style) == WEVA_OK);
                // Mix a geometry change outside the grid with a paint-only
                // change inside it. Layout may retain the grid, but paint
                // must consume its new style rather than reuse stale draws.
                if (step < 3) CHECK(weva_element_set_attribute(doc, weva_document_query(doc, "#c1"),
                    "style", step == 1 ? "background:#f80;color:blue" : "background:#08f;color:red") == WEVA_OK);
            }
            weva_document_set_viewport(full, 401, 300);
            weva_document_set_viewport(full, 400, 300);
            CHECK(weva_document_update(live, 0) == WEVA_OK);
            CHECK(weva_document_update(full, 0) == WEVA_OK);
            const Frame a = capture(live), b = capture(full);
            if (a != b) std::printf("  retained paint %s %d/%zu: %s\n", overflow, repeat, step, a.diff(b).c_str());
            CHECK(a == b);
            // This checks that unchanged geometry was actually retained. Old
            // draw buffers are still alive while a fresh frame is constructed,
            // so a full repaint cannot reuse this allocation by coincidence.
            if (step < 3) CHECK(cell_geometry(live) == previous);
        }
    }
    weva_document_destroy(live);
    weva_document_destroy(full);
}

void test_abi_incremental_retained_grid_paint() {
    for (const char* overflow : {"", "border-radius:0", "overflow:visible;border-radius:0",
            "overflow:visible;border-radius:0;transform:rotate(3deg);transform-origin:50% 50%"})
        check_retained_grid_paint(overflow);
}

void test_abi_decoration_updates() {
    const auto cfg = config();
    auto live = weva_document_create(&cfg), full = weva_document_create(&cfg);
    const char* css = "body{margin:0;color:#abc}#outer{width:280px;height:160px}"
        "#panel{width:200px;height:100px;padding:10px;background:#123;"
        "border:1px solid currentColor;border-radius:8px}";
    const char* html = "<body><div id=outer><div id=panel><span id=label>a</span></div></div></body>";
    for (auto doc : {live,full}) {
        CHECK(weva_document_add_css(doc,css,std::strlen(css)) == WEVA_OK);
        CHECK(weva_document_load_html(doc,html,std::strlen(html)) == WEVA_OK);
    }
    struct Step { const char* body; const char* outer; const char* panel; };
    const Step steps[] = {
        {"","",""}, {"","",""}, {"","",""},
        {"color:#f24","",""}, {"color:#abc","","background:currentColor"},
        {"color:currentColor","","background:currentColor"},
        {"","opacity:.5",""}, {"","opacity:.5",""},
        {"","transform:translate(13px,5px)",""},
        {"","filter:brightness(.8)",""}, {"","mix-blend-mode:multiply",""},
        {"","overflow:hidden;width:100px;height:50px;border-radius:9px",""},
        {"","overflow:hidden;width:100px;height:50px;border-radius:9px","position:absolute;left:3px;top:7px"},
        {"","","width:180px;height:80px;border-radius:13px;border-width:3px"},
        {"","","border:0"}, {"","","border:2px solid red;border-radius:0"},
        {"","","column-count:2;column-rule:1px solid red"},
        {"","","visibility:hidden"}, {"","",""},
        {"","","display:none"}, {"","",""}, {"","",""}
    };
    std::map<uint64_t,Frame::Draw> seen;
    for (size_t step=0;step<sizeof(steps)/sizeof(steps[0]);++step) {
        CHECK(weva_document_load_html(full,html,std::strlen(html)) == WEVA_OK);
        const auto& state=steps[step];
        const char* text=step%2 ? "a longer label" : "short";
        for (auto doc : {live,full}) {
            CHECK(weva_element_set_attribute(doc,weva_document_query(doc,"body"),"style",state.body) == WEVA_OK);
            CHECK(weva_element_set_attribute(doc,weva_document_query(doc,"#outer"),"style",state.outer) == WEVA_OK);
            CHECK(weva_element_set_attribute(doc,weva_document_query(doc,"#panel"),"style",state.panel) == WEVA_OK);
            CHECK(weva_element_set_text(doc,weva_document_query(doc,"#label"),text) == WEVA_OK);
            CHECK(weva_document_update(doc,0) == WEVA_OK);
        }
        const auto frame=capture(live);
        const auto reference=capture(full);
        if (frame!=reference) std::printf("decoration update step %zu: %s\n",step,frame.diff(reference).c_str());
        CHECK(frame==reference);
        size_t count=0;
        const auto* versions=weva_document_draw_versions(live,&count);
        CHECK(count==frame.draws.size());
        std::map<uint64_t,bool> unique;
        for (size_t i=0;i<count;++i) {
            CHECK(unique.emplace(versions[i],true).second);
            const auto old=seen.find(versions[i]);
            if (old!=seen.end()) {
                Frame a,b; a.draws.push_back(old->second); b.draws.push_back(frame.draws[i]);
                CHECK(a==b);
            } else seen.emplace(versions[i],frame.draws[i]);
        }
    }
    weva_document_destroy(live); weva_document_destroy(full);
}

void test_abi_draw_versions() {
    size_t count = 99;
    CHECK(weva_document_draw_versions(nullptr, &count) == nullptr && count == 0);
    const auto cfg = config();
    auto doc = weva_document_create(&cfg);
    CHECK(weva_document_draw_versions(doc, &count) == nullptr && count == 0);
    const char* css = "body{margin:0}div{width:90px;height:40px;background:#acf}"
                      "#b{background:linear-gradient(90deg,#13a,#5bd)}";
    const char* html = "<div id=a></div><div id=b>text</div><div id=c></div>";
    CHECK(weva_document_add_css(doc, css, std::strlen(css)) == WEVA_OK);
    CHECK(weva_document_load_html(doc, html, std::strlen(html)) == WEVA_OK);
    CHECK(weva_document_update(doc, 0) == WEVA_OK);
    std::map<uint64_t, Frame::Draw> seen;
    std::vector<uint64_t> previous;
    for (int step = 0; step < 9; ++step) {
        if (step == 1 || step == 2)
            weva_element_set_attribute(doc, weva_document_query(doc, "#a"), "style",
                                       step == 1 ? "background:#bfa" : "background:none");
        if (step == 3)
            weva_element_set_attribute(doc, weva_document_query(doc, "#b"), "style",
                                       "background:linear-gradient(90deg,#f31,#dab)");
        if (step == 4) weva_document_set_font_backend(doc, nullptr, 0);
        if (step == 5) weva_document_set_render_backend(doc, nullptr);
        if (step == 6) weva_document_load_html(doc, "", 0);
        if (step == 7) weva_document_load_html(doc, html, std::strlen(html));
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
        const Frame frame = capture(doc);
        const uint64_t* versions = weva_document_draw_versions(doc, &count);
        CHECK(count == frame.draws.size());
        CHECK((versions != nullptr) == (count != 0));
        size_t retained = 0, rebuilt = 0;
        std::map<uint64_t, bool> unique;
        for (size_t i = 0; i < count; ++i) {
            CHECK(versions[i] != 0 && unique.emplace(versions[i], true).second);
            const auto old = seen.find(versions[i]);
            if (old != seen.end()) {
                Frame a, b;
                a.draws.push_back(old->second); b.draws.push_back(frame.draws[i]);
                CHECK(a == b);
                ++retained;
            } else {
                CHECK(seen.empty() || versions[i] > seen.rbegin()->first);
                seen.emplace(versions[i], frame.draws[i]);
                ++rebuilt;
            }
        }
        if (step == 1) CHECK(retained > 0 && rebuilt > 0);
        if (step == 2) {
            CHECK(retained > 0 && count < previous.size());
            // The surviving draw moves earlier without changing its version.
            CHECK(count && versions[0] == previous[1]);
        }
        if (step == 4 || step == 5 || step == 7) CHECK(retained == 0 && rebuilt > 0);
        if (step == 8) CHECK(rebuilt == 0 && retained == count);
        previous.clear();
        if (count) previous.assign(versions, versions + count);
        const auto* published = versions;
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
        CHECK(weva_document_draw_versions(doc, &count) == published);
        CHECK(count == previous.size());
    }
    weva_document_destroy(doc);
}

void test_abi_incremental_glyph_preparation() {
    struct FontState {
        weva::StubFont font;
        weva::Bitmap bitmap;
        int empty_rasters = 0;
        std::vector<double> raster_sizes;
    } state[2];
    weva_font_backend fonts[2]{};
    const auto cfg = config();
    weva_document_t docs[2]{};
    const char* html = "<div id=dirty></div><main id=scaled><div id=text>A A</div>"
                       "<input id=field value='B B'><div id=clip><p>C C</p></div></main>";
    const char* css = "body{margin:0}#dirty{width:40px;height:20px;background:red}"
                      "#clip{height:1px;overflow:hidden}p{margin-top:30px}";
    for (int i = 0; i < 2; ++i) {
        fonts[i].user_data = &state[i];
        fonts[i].rasterize = [](void* data, uint64_t face, uint32_t glyph, double px,
                               weva_glyph_bitmap* out) -> int32_t {
            auto& s = *static_cast<FontState*>(data);
            s.raster_sizes.push_back(px);
            s.bitmap = {};
            if (!s.font.rasterize(weva::FaceHandle{face}, glyph, px,
                                  weva::RenderMode::Alpha8, &s.bitmap)) return 0;
            if (s.bitmap.width == 0 || s.bitmap.height == 0) ++s.empty_rasters;
            *out = {s.bitmap.data.data(), s.bitmap.width, s.bitmap.height, nullptr};
            return 1;
        };
        docs[i] = weva_document_create(&cfg);
        weva_document_set_font_backend(docs[i], &fonts[i], 1);
        CHECK(weva_document_add_css(docs[i], css, std::strlen(css)) == WEVA_OK);
        CHECK(weva_document_load_html(docs[i], html, std::strlen(html)) == WEVA_OK);
        CHECK(weva_document_update(docs[i], 0) == WEVA_OK);
        CHECK(state[i].empty_rasters > 0);
    }
    int viewport_width = 400;
    for (int step = 0; step < 15; ++step) {
        for (int i = 0; i < 2; ++i) {
            const auto doc = docs[i];
            const auto attr = [&](const char* selector, const char* name, const char* value) {
                CHECK(weva_element_set_attribute(doc, weva_document_query(doc, selector),
                                                 name, value) == WEVA_OK);
            };
            state[i].empty_rasters = 0;
            state[i].raster_sizes.clear();
            if (step == 0 || step == 10) attr("#dirty", "style", "background:blue");
            if (step == 1) attr("#dirty", "style", "background:none");
            if (step == 2) {
                CHECK(weva_element_set_text(doc, weva_document_query(doc, "#text"), "Z Z") == WEVA_OK);
            }
            if (step == 3) attr("#field", "value", "Q Q");
            if (step == 4) attr("#text", "style", "font-size:22px");
            if (step == 5) weva_document_set_font_backend(doc, &fonts[i], 1);
            if (step == 6) { viewport_width = 380; weva_document_set_viewport(doc, viewport_width, 300); }
            if (step == 7) attr("#clip", "style", "height:90px");
            if (step == 8) CHECK(weva_document_load_html(doc, html, std::strlen(html)) == WEVA_OK);
            if (step == 9) weva_document_set_render_backend(doc, nullptr);
            if (step == 11) attr("#scaled", "style", "transform:scale(.75);transform-origin:0 0");
            if (step == 12) attr("#text", "style", "transform:scale(2);transform-origin:0 0");
            if (step == 13) attr("#scaled", "style", "scale:1.25;translate:0.37px 0.62px");
            if (step == 14) attr("#scaled", "style", "transform:none");
        }
        // Same final viewport, but a forced complete layout/paint in the control.
        weva_document_set_viewport(docs[1], viewport_width + 1, 300);
        weva_document_set_viewport(docs[1], viewport_width, 300);
        CHECK(weva_document_update(docs[0], 0) == WEVA_OK);
        CHECK(weva_document_update(docs[1], 0) == WEVA_OK);
        const Frame live = capture(docs[0]), full = capture(docs[1]);
        if (live != full) std::printf("  glyph preparation step %d: %s\n", step, live.diff(full).c_str());
        CHECK(live == full);
        if (step == 11 || step == 12) {
            const double expected = step == 11 ? 12 : 24;
            CHECK(std::find(state[0].raster_sizes.begin(), state[0].raster_sizes.end(), expected) !=
                  state[0].raster_sizes.end());
        }
        // Successful empty rasters survive layout/renderer changes just like
        // visible slots. A new size or font backend must request them again.
        for (const auto& s : state) {
            if (step <= 3 || (step >= 6 && step <= 10)) CHECK(s.empty_rasters == 0);
            if (step == 4 || step == 5 || step == 11 || step == 12)
                CHECK(s.empty_rasters > 0);
        }
    }
    for (const auto doc : docs) weva_document_destroy(doc);
}

void test_abi_batched_glyph_preparation() {
    struct Request {
        uint64_t face; uint32_t glyph; double px;
        bool operator==(const Request& other) const {
            return face == other.face && glyph == other.glyph && px == other.px;
        }
    };
    struct State {
        weva::StubFont font;
        weva::Bitmap bitmap;
        std::vector<Request> prepared, rasterized;
        std::vector<Request> empty_rasterized, previously_empty;
        std::vector<size_t> batches;
        weva_status failure = WEVA_OK;
    } state[2];
    weva_font_backend fonts[2]{};
    weva_document_t docs[2]{};
    const auto prepare = +[](void* user, const weva_glyph_request* requests, size_t count) -> weva_status {
        auto& s = *static_cast<State*>(user);
        CHECK(count > 0 && count <= 256);
        s.batches.push_back(count);
        for (size_t i = 0; i < count; ++i) {
            const auto& r = requests[i];
            CHECK(std::isfinite(r.px) && r.px > 0 && std::round(r.px * 64) == r.px * 64);
            CHECK(r.px != 83); // display:none never contributes demand.
            for (size_t j = 0; j < i; ++j)
                CHECK(r.face != requests[j].face || r.glyph != requests[j].glyph || r.px != requests[j].px);
            s.prepared.push_back({r.face, r.glyph, r.px});
        }
        return s.failure;
    };
    std::string html = "<div style='display:none;font-size:83px'>HIDDEN</div><main id=scaled>";
    for (int i = 0; i < 8; ++i)
        html += "<div style='font-size:" + std::to_string(12 + i * 2) + "px'>"
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 !?</div>";
    html += "<input value='Field'><div style='writing-mode:vertical-rl'>Vertical</div>"
            "<select id=select><option>First</option><option>Second</option></select></main>";
    const char* css = "body{margin:0}#scaled{transform-origin:0 0}input,select{font-size:19px}";
    const auto cfg = config(1000, 1000);
    CHECK(weva_document_set_font_glyph_preparer(nullptr, prepare) == WEVA_ERR_INVALID_ARGUMENT);
    for (int i = 0; i < 2; ++i) {
        docs[i] = weva_document_create(&cfg);
        CHECK(weva_document_set_font_glyph_preparer(docs[i], prepare) == WEVA_ERR_INVALID_ARGUMENT);
        fonts[i].user_data = &state[i];
        fonts[i].rasterize = [](void* data, uint64_t face, uint32_t glyph, double px,
                               weva_glyph_bitmap* out) -> int32_t {
            auto& s = *static_cast<State*>(data);
            s.rasterized.push_back({face, glyph, px});
            s.bitmap = {};
            if (!s.font.rasterize(weva::FaceHandle{face}, glyph, px, weva::RenderMode::Alpha8, &s.bitmap)) return 0;
            if (s.bitmap.width == 0 || s.bitmap.height == 0) s.empty_rasterized.push_back({face, glyph, px});
            *out = {s.bitmap.data.data(), s.bitmap.width, s.bitmap.height, nullptr};
            return 1;
        };
        weva_document_set_font_backend(docs[i], &fonts[i], 1);
        if (i) CHECK(weva_document_set_font_glyph_preparer(docs[i], prepare) == WEVA_OK);
        CHECK(weva_document_set_css(docs[i], css, std::strlen(css)) == WEVA_OK);
        CHECK(weva_document_load_html(docs[i], html.data(), html.size()) == WEVA_OK);
        CHECK(weva_document_update(docs[i], 0) == WEVA_OK);
    }
    CHECK(state[1].batches.size() > 1);
    for (int step = 0; step < 5; ++step) {
        const Frame serial = capture(docs[0]), batched = capture(docs[1]);
        if (serial != batched) std::printf("batched glyph step %d: %s\n", step, serial.diff(batched).c_str());
        CHECK(serial == batched);
        // Every preparatory key is used by a real raster request; every new
        // raster miss was offered, including atlas overflow/repacking. The
        // bounded negative cache can collide after preparation, so paint may
        // recheck a key previously confirmed to be empty.
        for (const auto& r : state[1].prepared)
            CHECK(std::find(state[1].rasterized.begin(), state[1].rasterized.end(), r) != state[1].rasterized.end());
        for (const auto& r : state[1].rasterized) {
            const bool offered = std::find(state[1].prepared.begin(), state[1].prepared.end(), r) != state[1].prepared.end() ||
                std::find(state[1].previously_empty.begin(), state[1].previously_empty.end(), r) != state[1].previously_empty.end();
            if (!offered) std::printf("unprepared new raster step=%d face=%llu glyph=%u px=%.8f\n", step,
                                     static_cast<unsigned long long>(r.face), r.glyph, r.px);
            CHECK(offered);
        }
        for (int i = 0; i < 2; ++i) {
            state[i].previously_empty.insert(state[i].previously_empty.end(), state[i].empty_rasterized.begin(), state[i].empty_rasterized.end());
            state[i].empty_rasterized.clear();
            state[i].prepared.clear(); state[i].rasterized.clear(); state[i].batches.clear();
            if (step == 0) {
                const char* style = "transform:scale(.875);text-shadow:1px 1px 2px black";
                CHECK(weva_element_set_attribute(docs[i], weva_document_query(docs[i], "#scaled"), "style", style) == WEVA_OK);
            } else if (step == 1) {
                CHECK(weva_document_set_focus(docs[i], weva_document_query(docs[i], "#select")) == WEVA_OK);
                weva_document_key(docs[i], WEVA_KEY_SPACE, 0, 1);
                weva_document_key(docs[i], WEVA_KEY_SPACE, 0, 0);
            } else if (step == 2) {
                CHECK(weva_document_load_html(docs[i], html.data(), html.size()) == WEVA_OK);
            }
            CHECK(weva_document_update(docs[i], 0) == WEVA_OK);
        }
    }
    // Backend replacement clears the optional hook and invalidates atlas IDs.
    weva_document_set_font_backend(docs[1], &fonts[1], 1);
    state[1].prepared.clear();
    CHECK(weva_document_update(docs[1], 0) == WEVA_OK);
    CHECK(state[1].prepared.empty());
    CHECK(weva_document_set_font_glyph_preparer(docs[1], prepare) == WEVA_OK);
    state[1].failure = WEVA_ERR_INTERNAL;
    const char* changed = "<p style='font-size:27.375px'>New glyph demand</p>";
    CHECK(weva_document_load_html(docs[1], changed, std::strlen(changed)) == WEVA_OK);
    CHECK(weva_document_update(docs[1], 0) == WEVA_ERR_INTERNAL);
    CHECK(!capture(docs[1]).draws.empty()); // Normal callbacks still publish valid paint.
    state[1].failure = WEVA_OK;
    CHECK(weva_document_update(docs[1], 0) == WEVA_OK);
    CHECK(weva_document_set_font_glyph_preparer(docs[1], nullptr) == WEVA_OK);
    for (const auto doc : docs) weva_document_destroy(doc);
}

// A font whose bitmaps say which quarter of a pixel they were drawn for, so
// the published triangles and texture together give where every glyph is.
struct QuarterFont {
    static constexpr double kAdvance = 7.3;   // at 14px; the space has it too
    std::vector<uint8_t> bitmap;
    uint32_t quarters_seen = 0;

    weva_font_backend table() {
        weva_font_backend t{};
        t.user_data = this;
        t.face_metrics = [](void*, uint64_t, double px, double* ascent, double* descent, double* gap) -> int32_t {
            *ascent = px * 0.75; *descent = px * 0.25; *gap = 0;
            return 1;
        };
        t.glyph_index = [](void*, uint64_t, uint32_t codepoint, uint32_t* glyph) -> int32_t {
            *glyph = codepoint;
            return 1;
        };
        t.glyph_metrics = [](void*, uint64_t, uint32_t glyph, double px, double* advance, double* bearing_x,
                             double* bearing_y, int32_t* width, int32_t* height) -> int32_t {
            *advance = kAdvance * px / 14; *bearing_x = 1; *bearing_y = 5;
            *width = WEVA_GLYPH_ID(glyph) == ' ' ? 0 : 4; *height = WEVA_GLYPH_ID(glyph) == ' ' ? 0 : 5;
            return 1;
        };
        t.rasterize = [](void* user, uint64_t, uint32_t glyph, double, weva_glyph_bitmap* out) -> int32_t {
            auto& s = *static_cast<QuarterFont*>(user);
            s.quarters_seen |= 1u << WEVA_GLYPH_QUARTERS(glyph);
            if (WEVA_GLYPH_ID(glyph) == ' ') { *out = {}; return 1; }
            s.bitmap.assign(20, static_cast<uint8_t>(50 + 50 * WEVA_GLYPH_QUARTERS(glyph)));
            *out = {s.bitmap.data(), 4, 5, nullptr};
            return 1;
        };
        t.shape = [](void*, uint64_t, const char* text, size_t length, double px, uint32_t* glyphs,
                     double* advances, uint32_t* clusters, size_t capacity) -> size_t {
            for (size_t i = 0; i < length && i < capacity; ++i) {
                glyphs[i] = static_cast<unsigned char>(text[i]);
                advances[i] = kAdvance * px / 14;
                clusters[i] = static_cast<uint32_t>(i);
            }
            return length;
        };
        return t;
    }

    // Calls visit(first vertex, coverage of its bitmap) for each triangle of
    // text, two to a glyph and more where a clip cuts it. A glyph that was not
    // in the texture when the frame was published has no coverage.
    template <typename Visit> static void each_triangle(weva_document_t doc, Visit visit) {
        const uint64_t id = weva_document_glyph_texture(doc);
        size_t draws = 0, textures = 0;
        const weva_draw* d = weva_document_draws(doc, &draws);
        const weva_texture* t = weva_document_textures(doc, &textures);
        const weva_texture* atlas = nullptr;
        for (size_t i = 0; i < textures; ++i) if (id && t[i].id == id) atlas = &t[i];
        for (size_t i = 0; i < draws; ++i) {
            if (!id || d[i].texture_id != id) continue;
            CHECK(atlas);
            for (size_t v = 0; atlas && v + 2 < d[i].index_count; v += 3) {
                const weva_vertex& a = d[i].vertices[d[i].indices[v]];
                const weva_vertex& b = d[i].vertices[d[i].indices[v + 1]];
                const weva_vertex& c = d[i].vertices[d[i].indices[v + 2]];
                if (std::abs((b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y)) < 0.01f) continue;
                const int tx = static_cast<int>((a.u + b.u + c.u) / 3 * atlas->width);
                const int ty = static_cast<int>((a.v + b.v + c.v) / 3 * atlas->height);
                visit(a, atlas->rgba[(ty * atlas->width + tx) * 4 + 3]);
            }
        }
    }
};

void test_abi_subpixel_glyph_positions() {
    constexpr double kAdvance = QuarterFont::kAdvance;
    QuarterFont state;
    const weva_font_backend table = state.table();
    const auto cfg = config(400, 300);
    const auto doc = weva_document_create(&cfg);
    CHECK(weva_document_set_font_subpixel_positions(nullptr, 1) == WEVA_ERR_INVALID_ARGUMENT);
    CHECK(weva_document_set_font_subpixel_positions(doc, 1) == WEVA_ERR_INVALID_ARGUMENT);
    CHECK(weva_document_glyph_texture(doc) == 0);
    weva_document_set_font_backend(doc, &table, 1);

    // Glyph origins by row, across the page.
    const char* step_name = "";
    struct Glyph { double x; int quarters; };
    const auto glyphs = [&] {
        std::map<int, std::vector<Glyph>> rows;
        QuarterFont::each_triangle(doc, [&](const weva_vertex& a, int ink) {
            if (ink < 50 || ink % 50) std::printf("  %s: ink %d at %.2f,%.2f\n", step_name, ink, a.x, a.y);
            CHECK(ink >= 50 && ink % 50 == 0);
            CHECK(std::abs(a.x - std::round(a.x)) < 1e-3);
            CHECK(std::abs(a.y - std::round(a.y)) < 1e-3);
            rows[static_cast<int>(std::lround(a.y))].push_back({a.x - 1.0 + (ink / 50 - 1) * 0.25, ink / 50 - 1});
        });
        CHECK(!rows.empty());
        for (auto& row : rows) {
            auto& r = row.second;
            std::sort(r.begin(), r.end(), [](const Glyph& l, const Glyph& r) { return l.x < r.x; });
            // Both triangles of a glyph start at the same corner.
            r.erase(std::unique(r.begin(), r.end(), [](const Glyph& l, const Glyph& r) { return l.x == r.x; }), r.end());
        }
        return rows;
    };
    // Every glyph a whole number of steps after the first, to an eighth.
    const auto even = [&](const std::vector<Glyph>& row, double step) {
        for (const Glyph& g : row) {
            const double from = g.x - row.front().x, steps = std::round(from / step);
            if (std::abs(from - steps * step) > 0.2501)
                std::printf("  %s: glyph at %.3f is %.3f from its place\n", step_name, g.x, from - steps * step);
            CHECK(std::abs(from - steps * step) <= 0.2501);   // the first is rounded too
        }
    };
    const auto load = [&](const char* html) {
        CHECK(weva_document_load_html(doc, html, std::strlen(html)) == WEVA_OK);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
    };
    const auto set = [&](const char* selector, const char* style) {
        step_name = style;
        CHECK(weva_element_set_attribute(doc, weva_document_query(doc, selector), "style", style) == WEVA_OK);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
    };
    const char* css = "body{margin:0;font-size:14px;line-height:20px}p{margin:0;padding-left:10.3px}#box{width:300px}";
    CHECK(weva_document_set_css(doc, css, std::strlen(css)) == WEVA_OK);

    // Without the option, whole pixels and plain ids.
    load("<p>abc defg hi jkl</p>");
    CHECK(state.quarters_seen == 1);
    CHECK(weva_document_set_font_subpixel_positions(doc, 1) == WEVA_OK);
    CHECK(weva_document_update(doc, 0) == WEVA_OK);
    CHECK(state.quarters_seen == 15);
    auto rows = glyphs();
    CHECK(rows.size() == 1);
    if (!rows.empty()) {
        // The line starts on the pixel nearest 10.3, and every glyph is within
        // an eighth of its place from there, words included.
        const auto& row = rows.begin()->second;
        const int at[] = {0, 1, 2, 4, 5, 6, 7, 9, 10, 12, 13, 14};
        CHECK(row.size() == 12);
        for (size_t i = 0; i < row.size() && i < 12; ++i) CHECK(std::abs(row[i].x - (10 + at[i] * kAdvance)) <= 0.1251);
    }
    // Moving a line needs no new glyphs, wherever it goes.
    state.quarters_seen = 0;
    for (const char* style : {"margin-left:.4px", "margin-left:3.9px", "position:relative;left:7.6px", "transform:translate(5.3px,2.8px)"}) {
        set("p", style);
        for (const auto& row : glyphs()) even(row.second, kAdvance);
    }
    CHECK(state.quarters_seen == 0);

    // Updates that put the same text elsewhere in its line.
    load("<div id=box><p id=a>one <span id=s>two</span> three</p><p id=b>four <b>five</b> six</p>"
         "<input id=i value='field text'></div>");
    for (const char* style : {"text-align:center", "text-align:center;width:211.7px", "text-align:right;width:180.3px",
                              "letter-spacing:.37px", "letter-spacing:.37px;text-align:center",
                              "text-shadow:1px 1px 0 red", "text-shadow:1px 1px 3px red", "text-shadow:1px 1px 3px red;letter-spacing:1.1px",
                              "text-align:justify;width:101.9px", "text-indent:3.3px", ""}) {
        set("#a", style);
        const double step = kAdvance + (std::strstr(style, ".37px") ? 0.37 : std::strstr(style, "1.1px") ? 1.1 : 0);
        const auto now = glyphs();
        if (!std::strstr(style, "justify") && !std::strstr(style, "0 red") && !now.empty()) even(now.begin()->second, step);
        set("#b", style);
        glyphs();
        set("#i", style);
        glyphs();
    }
    for (const char* style : {"position:relative;left:.4px", "position:relative;left:2.6px", "padding-left:1.7px", "margin-left:.6px", ""}) {
        set("#s", style);
        glyphs();
    }
    for (const char* text : {"a", "longer words here", "b c d e f"}) {
        CHECK(weva_element_set_text(doc, weva_document_query(doc, "#s"), text) == WEVA_OK);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
        for (const auto& row : glyphs()) if (row.first < 40) even(row.second, kAdvance);
    }
    // Under a scale the grid is the screen's, not the page's.
    load("<div id=box><p>scaled text runs</p></div>");
    for (const char* style : {"transform-origin:0 0;transform:scale(1.25)", "transform-origin:0 0;transform:translate(3.3px,1.6px) scale(.8)",
                              "transform-origin:0 0;transform:scale(2);text-shadow:0 0 2px red"}) {
        set("#box", style);
        const double scale = std::strstr(style, "1.25") ? 1.25 : std::strstr(style, ".8") ? 0.8 : 2;
        for (const auto& row : glyphs()) even(row.second, kAdvance * scale);
    }
    // Large text has one bitmap a glyph.
    state.quarters_seen = 0;
    load("<p style='font-size:64px;line-height:70px'>Big text</p>");
    CHECK(state.quarters_seen == 1);
    glyphs();
    // Off again, and a new font clears it.
    load("<p>abc defg hi jkl</p>");
    state.quarters_seen = 0;
    CHECK(weva_document_set_font_subpixel_positions(doc, 0) == WEVA_OK);
    CHECK(weva_document_update(doc, 0) == WEVA_OK);
    CHECK(state.quarters_seen == 1);
    CHECK(weva_document_set_font_subpixel_positions(doc, 1) == WEVA_OK);
    weva_document_set_font_backend(doc, &table, 1);
    state.quarters_seen = 0;
    CHECK(weva_document_update(doc, 0) == WEVA_OK);
    CHECK(state.quarters_seen == 1);
    weva_document_destroy(doc);
}

void test_abi_incremental_flex_intrinsics() {
    const char* weighted_html = "<header>Before</header><main><div id=weighted></div>"
                                "<div></div></main><footer>After</footer>";
    check_with_sheet("border-box padding changes the flex shrink weight", weighted_html,
        "*{box-sizing:border-box}main{display:flex;width:150px;align-items:flex-start}"
        "main>div{width:100px;height:20px;background:#abc}#weighted{padding-left:100px}",
        "#weighted", "style", "padding-left:0");
    check_with_sheet("border-box padding changes the column shrink weight", weighted_html,
        "*{box-sizing:border-box}main{display:flex;flex-direction:column;width:150px;height:150px}"
        "main>div{width:100px;height:100px;background:#abc}#weighted{padding-top:100px}",
        "#weighted", "style", "padding-top:0");
    // A stretched item can have identical measured/final widths but different
    // natural/final heights. Skipping its speculative probe must still let
    // the parent resize siblings, wrap text and reapply cross-axis bounds.
    for (const char* variant : {
            "", "main{width:180px}aside{min-width:0}",
            "aside{min-height:110px;max-height:150px}",
            "main{height:auto}section{height:140px}",
            "main{flex-wrap:wrap}aside{min-width:160px}",
            "main{width:220px}section{width:160px;flex-shrink:0}",
            "main{width:500px}aside{flex-grow:1}",
            "main{width:auto;display:inline-flex}",
            "aside{max-width:100px}",
            "aside{min-width:min-content}",
            "aside{flex-basis:content}",
            "main{align-items:baseline}",
            "aside{height:50%;padding:4px}",
            "aside{display:flex;flex-direction:column}p{flex:1;min-height:0}",
            "main{flex-direction:column}",
            "main{width:280px}section{min-width:200px;max-width:20px;flex-grow:1}aside{flex-grow:1}",
            "main{display:grid;grid-template-columns:100px 140px}"}) {
        const std::string sheet = std::string(
            "body{margin:0}main{display:flex;width:320px;height:180px;gap:8px}"
            "section{width:100px;background:#234}aside{width:140px;background:#abc}"
            "p{margin:0}footer{height:20px;background:#456}") + variant;
        const char* markup = "<main><section>Sibling</section><aside><p id=title>A</p>"
                             "<p>Details</p></aside></main><footer>Footer</footer>";
        const auto cfg = config();
        weva_document_t docs[2]{};
        for (auto& doc : docs) {
            doc = weva_document_create(&cfg);
            CHECK(weva_document_add_css(doc, sheet.data(), sheet.size()) == WEVA_OK);
            CHECK(weva_document_load_html(doc, markup, std::strlen(markup)) == WEVA_OK);
            CHECK(weva_document_update(doc, 0) == WEVA_OK);
        }
        for (const char* title : {"B", "Long title that wraps across several lines",
                                  "unbreakable_title_changes_the_minimum_width", "A"}) {
            for (auto doc : docs)
                CHECK(weva_element_set_text(doc, weva_document_query(doc, "#title"), title) == WEVA_OK);
            // Keep identical glyph histories while forcing a complete control layout.
            weva_document_set_viewport(docs[1], 401, 300);
            weva_document_set_viewport(docs[1], 400, 300);
            CHECK(weva_document_update(docs[0], 0) == WEVA_OK);
            CHECK(weva_document_update(docs[1], 0) == WEVA_OK);
            const Frame live = capture(docs[0]), full = capture(docs[1]);
            if (live != full) std::printf("  stretched probe [%s / %s]: %s\n", variant, title, live.diff(full).c_str());
            CHECK(live == full);
        }
        for (auto doc : docs) weva_document_destroy(doc);
    }

    const char* html =
        "<main><nav><span class=hint><span class=btn>A</span>Load</span>"
        "<span class=hint><span class=btn id=button>B</span>Back</span></nav>"
        "<div>Unchanged content</div><div>More surrounding content</div></main>";
    const char* css =
        "main{position:relative;width:400px;height:150px}"
        "nav{position:absolute;bottom:0;left:0;right:0;display:flex;justify-content:center;gap:20px}"
        ".hint{display:flex;align-items:center;gap:12px}"
        ".btn{display:flex;width:34px;height:34px;align-items:center;justify-content:center;background:#abc}";
    check_with_sheet("natural flex width before imposing allocation", html, css, "#button",
                     "style", "padding-left:11px");
    check_with_sheet("natural flex width from border", html, css, "#button",
                     "style", "border:7px solid red");
    const std::string shrinking = std::string(css) +
        "nav{width:120px;right:auto}.hint{flex:1;min-width:0}.btn{min-width:0;padding-left:22px}";
    check_with_sheet("natural flex width after shrinking", html, shrinking.c_str(), "#button",
                     "style", "padding-left:0");

    // Switching between preserved and collapsed newlines changes intrinsic
    // contributions. Retained sibling lines must still match a fresh tree.
    const char* multiline = "<main><div id=text>aa bbbb\ncc</div>"
                            "<div>unchanged\nsibling</div></main>";
    for (const char* display : {"flex", "grid"}) {
        for (const char* before : {"normal", "pre", "pre-wrap", "pre-line"}) {
            const std::string sheet = std::string("main{display:") + display +
                ";width:140px;grid-template-columns:max-content max-content;gap:8px}"
                "main>div{font-size:16px;white-space:" + before + ";background:#abc}";
            for (const char* after : {"normal", "pre", "pre-wrap", "pre-line"}) {
                const std::string style = std::string("white-space:") + after;
                check_with_sheet("forced-break intrinsic width after restyle", multiline,
                                 sheet.c_str(), "#text", "style", style.c_str());
            }
        }
    }
}

void test_abi_incremental_item_box_edges() {
    std::string html = "<header id=sentinel></header><main id=items>";
    for (int i = 0; i < 12; ++i)
        html += "<div class=cell id=c" + std::to_string(i) + "><span class=bar></span></div>";
    html += "</main><footer></footer>";
    const std::string common =
        "*{box-sizing:border-box}body{margin:0;background:#111}"
        "header{width:120px;height:20px;background:#123}footer{height:20px;background:#456}"
        "#items{width:280px;gap:4px}.cell{height:64px;padding:2px;border:1px solid #789;background:#234}"
        ".bar{display:block;width:100%;height:6px;background:#abc}";
    struct Parent { const char* css; bool retains; };
    const Parent parents[] = {
        {"#items{display:grid;grid-template-columns:repeat(4,64px)}", true},
        {"#items{display:grid;grid-template-columns:64px 100px}.cell{padding:5%;margin:2%}", true},
        {"#items{display:grid;grid-template-columns:64px 100px}.cell{padding:5%;margin:2%;width:50%}", false},
        {"#items{display:grid;grid-template-columns:64px 100px}"
         ".cell{box-sizing:content-box;padding:5%;margin:2%;width:50%}", false},
        {"#items{display:flex;flex-wrap:wrap}.cell{width:64px;flex:none}", true},
        {"#items{display:flex;flex-direction:column;flex-wrap:nowrap}.cell{width:100%}", true},
        {"#items{display:flex;flex-direction:column;width:auto}.cell{width:100%}", false},
        {"#items{display:flex;flex-direction:column;flex-wrap:wrap;height:150px}.cell{width:100%}", false},
        {"body{display:flex;width:200px}#items{display:flex;flex-direction:column}.cell{width:100%}", false},
        {"#items{display:grid;grid-template-columns:repeat(4,1fr)}", false},
        {"#items{display:grid;grid-template-columns:repeat(4,auto)}", false},
        {"#items{display:grid;grid-template-columns:repeat(4,64px);justify-items:start}.bar{width:48px}", false},
        {"#items{display:grid;grid-template-columns:repeat(4,64px);justify-items:center}.bar{width:48px}", false},
        {"#items{display:grid;grid-template-columns:repeat(4,64px);justify-items:end}.bar{width:48px}", false},
        {"#items{display:grid;grid-template-columns:repeat(4,64px);grid-auto-rows:80px}"
         ".cell{height:auto}.bar{height:100%}", false},
        {"#items{display:flex}.cell{width:auto;flex:1;box-sizing:content-box}", false},
    };
    const char* mutations[] = {
        "padding-left:3px", "padding-left:11px", "padding-left:12px",
        "padding-left:11px;border-left-width:4px", "border-left-style:none",
        "padding-left:11px;order:-1", "padding-left:11px;grid-column:span 2",
        "padding-left:11px;align-self:end", "padding-left:11px;margin-left:auto",
        "padding-left:11px;width:20px", "padding-left:11px;height:80px",
        "padding-left:11px;position:relative;left:4px", "padding-left:80px", "",
    };
    for (const Parent& parent : parents) {
        const std::string css = common + parent.css;
        const auto cfg = config();
        auto live = weva_document_create(&cfg);
        CHECK(weva_document_add_css(live, css.data(), css.size()) == WEVA_OK);
        CHECK(weva_document_load_html(live, html.data(), html.size()) == WEVA_OK);
        CHECK(weva_document_update(live, 0) == WEVA_OK);
        const auto target = weva_document_query(live, "#c7");
        for (size_t i = 0; i < sizeof(mutations) / sizeof(mutations[0]); ++i) {
            size_t count = 0;
            const auto* versions = weva_document_draw_versions(live, &count);
            const auto sentinel_version = count > 1 ? versions[1] : 0;
            CHECK(weva_element_set_attribute(live, target, "style", mutations[i]) == WEVA_OK);
            // Geometry-only hit testing followed by painting must preserve all
            // invalidation even when a parent allocation was reused.
            CHECK(weva_document_update_geometry(live) == WEVA_OK);
            CHECK(weva_document_update(live, 0) == WEVA_OK);
            const Frame expected = build(html.c_str(), css.c_str(), [&](weva_document_t fresh) {
                weva_element_set_attribute(fresh, weva_document_query(fresh, "#c7"), "style", mutations[i]);
            });
            const Frame actual = capture(live);
            if (actual != expected)
                std::printf("item edge %s {%s}: %s\n", parent.css, mutations[i], actual.diff(expected).c_str());
            CHECK(actual == expected);
            if (parent.retains && i < 3) {
                versions = weva_document_draw_versions(live, &count);
                CHECK(count > 1 && versions[1] == sentinel_version);
            }
        }
        weva_document_destroy(live);
    }
}

namespace {
void check_intrinsic_block_boundaries() {
    const char* variants[] = {
        "", "main{display:flex}", "main{display:flex;width:130px}",
        "main{display:flex;align-items:baseline}",
        "main{display:flex}aside{flex:1}",
        "main{display:flex}aside{min-width:max-content}",
        "aside{width:auto}", "aside{width:50%}",
        "aside{width:min-content}", "aside{max-width:min-content}",
        "aside{display:inline-block}",
        "aside{display:grid;grid-template-columns:auto}",
        "aside{display:flex;flex-direction:column;align-items:start}",
        "main{display:grid;grid-template-columns:auto 1fr}",
        "#label{height:42px}main{display:flex;align-items:baseline}",
        "#label{height:42px}main{display:inline-block}",
        "#label{height:42px}section{display:inline-block}",
        "#label{height:42px}main{display:grid;align-items:baseline}",
    };
    const std::string html = "<header>unchanged header</header><main><aside id='panel'>"
        "<section><p id='label'>short</p></section><p id='other'>unchanged sibling</p>"
        "</aside><article>outside</article></main><footer>unchanged footer</footer>";
    for (const char* variant : variants) {
        const std::string css = std::string("html,body{margin:0}*{box-sizing:border-box}"
            "body{font-size:10px}aside{width:180px;padding:4px;background:#123}"
            "p{margin:0;line-height:14px}article{width:60px}header,footer{height:30px}") + variant;
        const auto cfg = config();
        weva_document_t docs[2] = {weva_document_create(&cfg), weva_document_create(&cfg)};
        for (auto doc : docs) {
            CHECK(weva_document_add_css(doc, css.data(), css.size()) == WEVA_OK);
            CHECK(weva_document_load_html(doc, html.data(), html.size()) == WEVA_OK);
            CHECK(weva_document_update(doc, 0) == WEVA_OK);
        }
        const char* values[] = {"longer label", "x", "a much longer wrapping label with several words", "short", "longer label", "x"};
        for (size_t step = 0; step < 6; ++step) {
            for (auto doc : docs) {
                CHECK(weva_element_set_text(doc, weva_document_query(doc, "#label"), values[step]) == WEVA_OK);
                // Force later parent allocation to consume the updated intrinsic
                // exports, including a simultaneous ancestor style change.
                if (step >= 3) CHECK(weva_element_set_attribute(doc, weva_document_query(doc, "main"),
                    "style", step == 3 ? "width:90px" : step == 4 ? "width:320px" : "width:200px") == WEVA_OK);
            }
            weva_document_set_viewport(docs[1], cfg.viewport_width + 1, cfg.viewport_height);
            weva_document_set_viewport(docs[1], cfg.viewport_width, cfg.viewport_height);
            for (auto doc : docs) CHECK(weva_document_update(doc, 0) == WEVA_OK);
            const auto actual = capture(docs[0]), expected = capture(docs[1]);
            if (actual != expected) std::printf("intrinsic boundary %s step %zu: %s\n", variant, step, actual.diff(expected).c_str());
            CHECK(actual == expected);
        }
        for (auto doc : docs) weva_document_destroy(doc);
    }
}

void check_retained_item_subtrees() {
    const char* cases[] = {
        "", // Fixed areas keep nested percentage bars unchanged.
        "#panel{grid-template-columns:repeat(4,minmax(0,1fr))}",
        "#panel{grid-template-columns:repeat(4,auto)}.cell{width:auto}",
        "#panel{display:flex;flex-wrap:wrap}.cell{width:72px;flex:none}",
        "#panel{display:flex;align-items:baseline}.cell{width:72px;flex:none}",
        ".cell{height:auto;padding:0}.icon{margin:13px 0 -3px}",
        "#panel{height:260px;grid-auto-rows:1fr}.cell{height:auto}.track{height:100%}",
        "#panel{position:relative}.icon{position:absolute;left:25%;top:10px}",
        ".cell{position:relative}.icon{position:absolute;right:0;bottom:0}",
        "#panel{grid-template-columns:repeat(4,minmax(0,1fr));min-width:max-content}",
        "#panel{grid-template-columns:repeat(4,minmax(0,1fr));max-width:min-content}",
        ".cell{width:60px;margin-inline:auto}",
        "#panel{height:260px}.cell{height:auto;min-height:60%}",
        "#panel{display:flex;justify-content:center}.cell{height:auto;flex:0 0 auto}",
        "#panel{display:flex}.cell{height:auto;flex:1 1 0;min-width:0}",
        "#panel{display:flex;flex-direction:column;align-items:start}.cell{height:auto;flex:none}",
        "#panel{display:flex;justify-content:center}.cell{height:auto;flex:none}.track{width:24px}",
        "#panel{display:flex}.cell{height:auto;flex:none}.track{width:24px;margin-left:2%}",
        "#panel{display:flex}.cell{height:auto;flex:none}.track{width:24px;min-width:25%}",
        "#panel{display:flex}.cell{height:auto;flex:none}.track{width:24px;margin-inline:auto}",
        "#panel{display:flex}.cell{width:auto;height:auto;flex:1 1 0%;min-width:0}",
        "#panel{display:flex;align-items:baseline}.cell{width:auto;height:auto;flex:1 1 12px;min-width:0}",
        "#panel{display:flex;flex-wrap:wrap}.cell{width:auto;height:auto;flex:1 1 50px;min-width:24px}",
        "#panel{display:flex}.cell{width:auto;height:auto;flex:1 1 0%;min-width:0}.track{height:40%}",
        "#panel{display:flex}.cell{width:auto;height:auto;flex:1 1 0%;min-width:0;max-width:50px}",
        "#panel{display:flex;align-items:baseline}.cell{display:grid;grid-template-columns:1fr;width:72px;height:64px;flex:none}",
        "#panel{display:flex;align-items:baseline}.cell{display:flex;flex-direction:column;width:72px;height:64px;flex:none}",
    };
    for (size_t variant = 0; variant < sizeof(cases) / sizeof(cases[0]); ++variant) {
        const std::string css = std::string(
            "*{box-sizing:border-box}body{margin:0}header{height:10px;background:#abc}"
            "#panel{display:grid;grid-template-columns:repeat(4,72px);gap:4px;"
            "width:340px;padding:12px;background:#123}"
            ".cell{height:64px;padding:3px;background:#456}"
            ".icon{width:24px;height:20px;background:#def}"
            ".track{width:100%;height:10px;background:#789}"
            ".fill{width:75%;height:100%;background:#4af}") + cases[variant];
        std::string html = "<header></header><div id=panel>";
        for (int i = 0; i < 20; ++i) {
            html += "<div class=cell id=c" + std::to_string(i) + ">";
            if (variant == 4) html += "Baseline label";
            else if (variant >= 20) html += "Baseline label that wraps at its allocated width";
            else html += "<div class=icon></div><div class=track><div class=fill></div></div>";
            html += "</div>";
        }
        html += "</div><footer>Outside</footer>";
        const auto cfg = config();
        weva_document_t docs[] = {weva_document_create(&cfg), weva_document_create(&cfg)};
        for (auto doc : docs) {
            CHECK(weva_document_add_css(doc, css.data(), css.size()) == WEVA_OK);
            CHECK(weva_document_load_html(doc, html.data(), html.size()) == WEVA_OK);
            CHECK(weva_document_update(doc, 0) == WEVA_OK);
        }
        struct Mutation { const char* selector; const char* value; };
        const Mutation mutations[] = {
            {"#panel", "padding:11px"}, {"#panel", "padding:12px"},
            // For growing zero-basis items this makes their final width equal
            // the cached natural width: validate even without a resize call.
            {"#c0", "margin-left:-6080px"}, {"#c0", ""},
            {"#c7", "padding:7px"}, {"#panel", "padding:11px"},
            {"#panel", "padding:12px;border:2px solid red"},
            {"#panel", "padding:11px;height:300px"},
            {"#c7", "font-size:24px;padding:4px"}, {"#panel", "padding:12px"},
            {"#panel", "padding:11px;width:300px"},
            {"#panel", "padding:12px;grid-template-columns:repeat(3,minmax(0,1fr))"},
            {"#c7", "padding:9px"}, {"#panel", "padding:11px"},
        };
        for (const auto& mutation : mutations) {
            for (auto doc : docs) {
                CHECK(weva_element_set_attribute(doc, weva_document_query(doc, mutation.selector),
                                                "style", mutation.value) == WEVA_OK);
                if (std::strcmp(mutation.selector, "#c7") == 0)
                    CHECK(weva_element_set_attribute(doc, weva_document_query(doc, "#c8"),
                                                    "style", "padding:10px") == WEVA_OK);
            }
            weva_document_set_viewport(docs[1], cfg.viewport_width + 1, cfg.viewport_height);
            weva_document_set_viewport(docs[1], cfg.viewport_width, cfg.viewport_height);
            CHECK(weva_document_update_geometry(docs[0]) == WEVA_OK);
            for (auto doc : docs) CHECK(weva_document_update(doc, 0) == WEVA_OK);
            const auto live = capture(docs[0]), full = capture(docs[1]);
            if (live != full) std::printf("retained item %zu %s {%s}: %s\n", variant,
                mutation.selector, mutation.value, live.diff(full).c_str());
            CHECK(live == full);
            std::string dumps[2];
            for (size_t i = 0; i < 2; ++i) {
                const size_t n = weva_document_layout_dump(docs[i], "retained", nullptr, 0);
                dumps[i].resize(n + 1);
                weva_document_layout_dump(docs[i], "retained", &dumps[i][0], dumps[i].size());
                dumps[i].resize(n);
            }
            CHECK(dumps[0] == dumps[1]);
        }
        for (auto doc : docs) weva_document_destroy(doc);
    }
}
}

// Reflow the surrounding flex allocation while a large grid stays clean.
// Advance far enough to cross animation reversals, then change the grid,
// viewport, and a width allocation so both retention and materialization run.
void test_abi_incremental_grid_animation() {
    check_intrinsic_block_boundaries();
    check_retained_item_subtrees();
    const std::string css =
        "*{box-sizing:border-box}html,body{margin:0;height:100%}"
        ".app{display:flex;flex-direction:column;height:100vh;padding:6px;gap:7px}"
        ".live{display:flex;gap:4px}.counter{width:70px;animation:grow .9s linear infinite alternate}"
        "@keyframes grow{from{font-size:10px}to{font-size:24px}}"
        ".gridwrap{flex:1;min-width:0;padding:4px;overflow:auto;border-radius:5px;background:#123}"
        ".grid{display:grid;grid-template-columns:repeat(4,1fr);gap:3px}"
        ".cell{display:flex;flex-direction:column;padding:3px;gap:2px;background:#456}"
        ".label{font-size:11px;text-transform:uppercase}"
        ".bar{height:6px;overflow:hidden}.fill{height:100%;width:60%;background:#acf}";
    std::string html = "<div class=app><div class=live><span class=counter>61%</span>"
                       "<span class=counter>47%</span></div><div class=gridwrap><div class=grid>";
    for (int i = 0; i < 48; ++i)
        html += "<div class=cell><span class=label>cell " + std::to_string(i) +
                "</span><div class=bar><div class=fill></div></div></div>";
    html += "</div></div></div>";
    for (int scenario = 0; scenario < 3; ++scenario) {
        const bool row = scenario == 1;
        const weva_config cfg = config();
        const std::string sheet = css + (row ?
            ".app{flex-direction:row}.live{flex:none;width:80px;animation:wide 1s linear infinite alternate}"
            "@keyframes wide{from{width:80px}to{width:130px}}" : "") +
            (scenario == 2 ? ".bar{height:70%}" : ""); // auto-parent height dependency: reflow
        auto live = weva_document_create(&cfg), full = weva_document_create(&cfg);
        for (auto doc : {live, full}) {
            CHECK(weva_document_add_css(doc, sheet.data(), sheet.size()) == WEVA_OK);
            CHECK(weva_document_load_html(doc, html.data(), html.size()) == WEVA_OK);
            CHECK(weva_document_update(doc, 0) == WEVA_OK);
        }
        std::vector<weva_element_t> elements(512);
        const size_t count = weva_document_query_all(live, "*", elements.data(), elements.size());
        CHECK(count > 0 && count < elements.size());
        for (int frame = 0; frame < 36; ++frame) {
            const int width = frame < 18 ? 400 : 460;
            for (auto doc : {live, full}) {
                if (frame == 18) weva_document_set_viewport(doc, width, 300);
                if (frame == 10 || frame == 22)
                    weva_element_set_attribute(doc, weva_document_query(doc, ".grid"),
                                               "style", frame == 10 ? "padding:7px" : "padding:0");
                if (frame == 12 || frame == 24)
                    CHECK(weva_element_set_scroll(doc, weva_document_query(doc, ".gridwrap"),
                                                  0, frame == 12 ? 100 : 0) == WEVA_OK);
                if (frame % 9 == 8)
                    weva_element_set_attribute(doc, weva_document_query(doc, ".cell:last-child .label"),
                                               "style", frame % 2 ? "padding-left:3px" : "padding-left:8px");
            }
            weva_document_set_viewport(full, width + 1, 300);
            weva_document_set_viewport(full, width, 300);
            CHECK(weva_document_update(live, .137) == WEVA_OK);
            CHECK(weva_document_update(full, .137) == WEVA_OK);
            const Frame a = capture(live), b = capture(full);
            if (a != b) std::printf("  animated grid scenario=%d frame=%d: %s\n", scenario, frame, a.diff(b).c_str());
            CHECK(a == b);
            for (size_t i = 0; i < count; ++i) {
                double av[4] = {}, bv[4] = {};
                CHECK(weva_element_bounds(live, elements[i], &av[0], &av[1], &av[2], &av[3]) ==
                      weva_element_bounds(full, elements[i], &bv[0], &bv[1], &bv[2], &bv[3]));
                for (int k = 0; k < 4; ++k) CHECK(av[k] == bv[k]);
            }
        }
        weva_document_destroy(live); weva_document_destroy(full);
    }
}

// Optional integration gate: the shipped samples, with a whole-layout control
// whose DOM, animation clocks and glyph history remain identical. A viewport
// round trip forces recomputation without resetting any of those inputs.
void test_abi_incremental_corpus() {
    const char* corpus = std::getenv("WEVA_INCREMENTAL_CORPUS");
    if (!corpus) return;
    // A gate that names a folder means it to be read: a wrong path or an
    // empty folder must not pass. directory_iterator throws, and this build
    // has exceptions off, so an absent one is checked rather than caught.
    std::error_code corpus_ec;
    const bool readable = std::filesystem::is_directory(corpus, corpus_ec);
    if (!readable) std::printf("no corpus at %s\n", corpus);
    CHECK(readable);
    if (!readable) return;
    // WEVA_INCREMENTAL_SUBPIXEL=1 draws the pages with a font that takes glyphs
    // at quarter pixels, and also checks that no frame misses one.
    const bool quarters = std::getenv("WEVA_INCREMENTAL_SUBPIXEL") != nullptr;
    QuarterFont font;
    const weva_font_backend table = font.table();
    int pages = 0;
    const auto read = [](const std::filesystem::path& p) {
        std::ifstream f(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    };
    for (const auto& entry : std::filesystem::directory_iterator(corpus)) {
        if (entry.path().extension() != ".html") continue;
        ++pages;
        const std::string html = read(entry.path());
        auto css_path = entry.path();
        css_path.replace_extension(".css");
        const std::string css = read(css_path);
        const weva_config cfg = config(1280, 720);
        weva_document_t live = weva_document_create(&cfg), full = weva_document_create(&cfg);
        for (weva_document_t doc : {live, full}) {
            if (quarters) {
                weva_document_set_font_backend(doc, &table, 1);
                CHECK(weva_document_set_font_subpixel_positions(doc, 1) == WEVA_OK);
            }
            if (!css.empty()) CHECK(weva_document_add_css(doc, css.data(), css.size()) == WEVA_OK);
            CHECK(weva_document_load_html(doc, html.data(), html.size()) == WEVA_OK);
            CHECK(weva_document_update(doc, 0) == WEVA_OK);
        }
        std::vector<weva_element_t> elements(16384);
        const size_t count = weva_document_query_all(live, "*", elements.data(), elements.size());
        CHECK(count > 0 && count <= elements.size());
        if (count == 0 || count > elements.size()) {
            weva_document_destroy(live); weva_document_destroy(full); continue;
        }
        // WEVA_INCREMENTAL_TARGETS=N adds N evenly spaced elements, each given
        // layout edits that reach relative and absolute boxes as well: insets
        // move a positioned box, a width resizes it, padding reflows it.
        std::vector<std::pair<weva_element_t, const char*>> steps;
        for (int step = 0; step < 9; ++step)
            steps.emplace_back(elements[step < 6 ? count - 1 : count / 2],
                               step < 3 ? (step % 2 ? "background:#123456" : "background:#123457")
                                        : (step % 2 ? "padding-left:11px" : "padding-left:12px"));
        const char* extra = std::getenv("WEVA_INCREMENTAL_TARGETS");
        const size_t targets = extra ? std::min(count, static_cast<size_t>(std::atoi(extra))) : 0;
        for (size_t t = 0; t < targets; ++t) {
            const weva_element_t target = elements[t * count / targets];
            for (const char* style : {"padding-left:11px", "top:3px;left:2px", "width:37px",
                                      "padding-left:12px;top:4px", ""})
                steps.emplace_back(target, style);
        }
        for (size_t step = 0; step < steps.size(); ++step) {
            const weva_element_t target = steps[step].first;
            const char* style = steps[step].second;
            for (weva_document_t doc : {live, full})
                CHECK(weva_element_set_attribute(doc, target, "style", style) == WEVA_OK);
            weva_document_set_viewport(full, 1281, 720);
            weva_document_set_viewport(full, 1280, 720);
            const double dt = step < 6 || step >= 9 ? 0 : 1.0 / 60;
            CHECK(weva_document_update(live, dt) == WEVA_OK);
            CHECK(weva_document_update(full, dt) == WEVA_OK);
            const Frame a = capture(live), b = capture(full);
            size_t missing = 0;
            if (quarters) QuarterFont::each_triangle(live, [&](const weva_vertex&, int ink) { missing += ink < 50; });
            if (missing) std::printf("  corpus %s step %zu (%s): %zu triangles of text have no glyph\n",
                                     entry.path().stem().string().c_str(), step, style, missing);
            CHECK(missing == 0);
            if (a != b) {
                // Which element the step edited, so a failure names it.
                char tag[64] = {}, cls[256] = {}, id[128] = {};
                weva_element_tag_name(live, target, tag, sizeof tag);
                weva_element_attribute(live, target, "class", cls, sizeof cls);
                weva_element_attribute(live, target, "id", id, sizeof id);
                if (std::getenv("WEVA_CORPUS_BOXES")) {
                    std::vector<weva_box> la(8192), fa(8192);
                    const size_t ln = weva_document_boxes(live, la.data(), la.size());
                    const size_t fn = weva_document_boxes(full, fa.data(), fa.size());
                    std::printf("    boxes live %zu full %zu\n", ln, fn);
                    int shown = 0;
                    for (size_t k = 0; k < ln && k < fn && shown < 6; ++k) {
                        const weva_box& x = la[k];
                        const weva_box& y = fa[k];
                        if (x.parent != y.parent || x.kind != y.kind || x.element != y.element || x.x != y.x ||
                            x.y != y.y || x.width != y.width || x.height != y.height) {
                            char t1[64] = {}, c1[128] = {};
                            if (x.element) { weva_element_tag_name(live, x.element, t1, sizeof t1);
                                             weva_element_attribute(live, x.element, "class", c1, sizeof c1); }
                            std::printf("    box %zu <%s.%s> live p%u k%u (%g,%g %gx%g) full p%u k%u (%g,%g %gx%g)\n", k, t1, c1,
                                        x.parent, x.kind, x.x, x.y, x.width, x.height, y.parent, y.kind, y.x, y.y, y.width, y.height);
                            ++shown;
                        }
                    }
                }
                if (std::getenv("WEVA_CORPUS_DRAWS")) {
                    for (size_t d = 0; d < a.draws.size() && d < b.draws.size(); ++d)
                        if (a.draws[d].kind != b.draws[d].kind || a.draws[d].vertices != b.draws[d].vertices)
                            std::printf("    draw %zu: live kind %d (%zu verts, %dx%d tex) vs full kind %d (%zu verts, %dx%d tex)\n", d,
                                        a.draws[d].kind, a.draws[d].vertices.size(), a.draws[d].tex_w, a.draws[d].tex_h,
                                        b.draws[d].kind, b.draws[d].vertices.size(), b.draws[d].tex_w, b.draws[d].tex_h);
                }
                std::printf("  corpus %s step %zu (%s) on <%s class='%s' id='%s'>: %s\n",
                            entry.path().stem().string().c_str(), step, style, tag, cls, id,
                            a.diff(b).c_str());
            }
            CHECK(a == b);
            for (size_t i = 0; i < count; ++i) {
                double av[4] = {}, bv[4] = {};
                CHECK(weva_element_bounds(live, elements[i], &av[0], &av[1], &av[2], &av[3]) ==
                      weva_element_bounds(full, elements[i], &bv[0], &bv[1], &bv[2], &bv[3]));
                for (int k = 0; k < 4; ++k) {
                    if (av[k] != bv[k]) std::printf("  corpus %s step %zu element %zu axis %d: %.17g vs %.17g\n",
                        entry.path().stem().string().c_str(), step, i, k, av[k], bv[k]);
                    CHECK(av[k] == bv[k]);
                }
            }
        }
        std::printf("  incremental corpus: %s\n", entry.path().stem().string().c_str());
        weva_document_destroy(live); weva_document_destroy(full);
    }
    CHECK(pages > 0);
}


void test_abi_incremental_backdrop_lifecycle() {
    const char* html = "<section id=parent><dialog id=d>Dialog</dialog>"
        "<div id=p popover>Popover</div><div id=stable>Stable</div></section>";
    const char* css = "html,body{margin:0}#parent{--shade:rgba(20,40,80,.5)}"
        "dialog,[popover]{width:120px;height:60px}"
        "::backdrop{background:var(--shade)}"
        ".hot::backdrop{background:rgba(80,40,20,.7)}"
        "#stable{width:100px;height:40px;background:green}";
    const auto cfg = config();
    const auto live = weva_document_create(&cfg), full = weva_document_create(&cfg);
    for (const auto doc : {live, full}) {
        weva_document_add_css(doc, css, std::strlen(css));
        weva_document_load_html(doc, html, std::strlen(html));
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
    }
    for (int round = 0; round < 3; ++round) for (int step = 0; step < 12; ++step) {
        for (const auto doc : {live, full}) {
            const auto d = weva_document_query(doc, "#d"), p = weva_document_query(doc, "#p");
            switch (step) {
                case 0: weva_element_show_dialog(doc, d, 1); break;
                case 1: weva_element_show_popover(doc, p); break;
                case 2: weva_element_set_attribute(doc, d, "class", "hot"); break;
                case 3: weva_element_show_dialog(doc, d, 0); break;
                case 4: weva_element_hide_popover(doc, p); break;
                case 5:
                    // Neither backdrop is generated now. Reopening must
                    // consume changes to both own and inherited declarations.
                    weva_element_set_attribute(doc, d, "class", "");
                    weva_element_set_attribute(doc, p, "class", "hot");
                    weva_element_set_attribute(doc, weva_document_query(doc, "#parent"),
                        "style", round % 2 ? "--shade:rgba(60,20,80,.3)" : "--shade:rgba(20,80,60,.8)");
                    break;
                case 6: weva_element_show_dialog(doc, d, 1); weva_element_show_popover(doc, p); break;
                case 7: weva_element_set_attribute(doc, p, "class", ""); break;
                case 8: weva_element_close_dialog(doc, d); weva_element_hide_popover(doc, p); break;
                case 9: weva_element_show_popover(doc, p); weva_element_show_dialog(doc, d, 1); break;
                case 10: weva_element_remove(doc, d); weva_element_remove(doc, p); break;
                case 11: weva_document_load_html(doc, html, std::strlen(html)); break;
            }
        }
        weva_document_set_viewport(full, 401, 300);
        weva_document_set_viewport(full, 400, 300);
        CHECK(weva_document_update(live, 0) == WEVA_OK);
        CHECK(weva_document_update(full, 0) == WEVA_OK);
        const auto a = capture(live), b = capture(full);
        if (a != b) std::printf("  backdrop lifecycle %d/%d: %s\n", round, step, a.diff(b).c_str());
        CHECK(a == b);
    }
    weva_document_destroy(live);
    weva_document_destroy(full);
}

void test_abi_incremental_form_state() {
    // Type is a layout input even when author rules suppress all UA style
    // differences. Compare the whole frame with a fresh document in both
    // directions, including type removal and invalid/mixed-case values.
    const char* baseline_css =
        "body{margin:0;padding:12px;font:16px sans-serif}"
        "#field{display:inline-block;box-sizing:border-box;width:90px;height:34px;"
        "margin:7px 0 2px;padding:3px 4px 5px;border:1px solid #555;"
        "border-radius:0;background:white;color:black;font:inherit;overflow:hidden}";
    for (const char* initial : {"text", "checkbox", "radio", "range", "image"}) {
        const std::string html = std::string("<input id=field type='") + initial +
            "' value='1'><span>Label</span>";
        for (const char* type : {"text", "number", "checkbox", "RADIO", "range", "image", "unknown", ""})
            check_with_sheet("input type baseline", html.c_str(), baseline_css, "#field", "type",
                             *type ? type : nullptr);
    }
    const char* html = "<form id=f><input id=t value=seed placeholder=hint>"
        "<textarea id=a placeholder=hint>seed</textarea><input id=c type=checkbox checked>"
        "<select id=s><option value=a selected>A</option><option value=b>B</option></select>"
        "<input id=r type=range value=2 step=3 max=20></form><div id=stable>stable content</div>";
    const char* css = "html,body{margin:0}input,textarea,select{display:block;width:150px;height:40px}"
        "textarea{height:60px;white-space:pre-wrap}input:checked+select{color:red}"
        "input[value=next]{border:2px solid green}textarea:placeholder-shown{padding:4px}"
        "#stable{background:linear-gradient(red,blue);width:100px;height:40px}";
    const weva_config cfg = config();
    const auto live = weva_document_create(&cfg), full = weva_document_create(&cfg);
    for (const auto doc : {live, full}) {
        weva_document_add_css(doc, css, std::strlen(css));
        weva_document_load_html(doc, html, std::strlen(html)); weva_document_update(doc, 0);
        weva_document_set_focus(doc, weva_document_query(doc, "#a")); weva_document_update(doc, 0);
    }
    for (int round = 0; round < 3; ++round) for (int step = 0; step < 12; ++step) {
        const std::string long_value = std::string(round ? 512 : 40, 'a') + "\nbeta gamma";
        for (const auto doc : {live, full}) {
            const auto a = weva_document_query(doc, "#a"), t = weva_document_query(doc, "#t");
            switch (step) {
                case 0: case 1:
                    weva_element_set_value(doc, t, long_value.c_str());
                    weva_element_set_value(doc, a, long_value.c_str()); break;
                case 2: weva_element_set_value(doc, weva_document_query(doc, "#s"), "b"); break;
                case 3: weva_element_set_value(doc, weva_document_query(doc, "#c"), ""); break;
                case 4:
                    weva_element_set_attribute(doc, t, "value", "next");
                    weva_element_set_text(doc, a, "new default\nsecond line"); break;
                case 5: case 9: case 11: weva_document_reset_form(doc, weva_document_query(doc, "#f")); break;
                case 6: weva_element_set_selection(doc, a, 2, 6); break;
                case 7: weva_element_set_value(doc, t, ""); weva_element_set_value(doc, a, ""); break;
                case 8: weva_element_set_value(doc, weva_document_query(doc, "#r"), "10"); break;
                case 10: weva_element_set_attribute(doc, a, "style", round % 2 ? "padding:2px" : "padding:8px"); break;
            }
        }
        weva_document_set_viewport(full, 401, 300); weva_document_set_viewport(full, 400, 300);
        weva_document_update(live, 0); weva_document_update(full, 0);
        const Frame a = capture(live), b = capture(full);
        if (a != b) std::printf("  form state %d/%d: %s\n", round, step, a.diff(b).c_str());
        CHECK(a == b);
    }
    weva_document_destroy(live); weva_document_destroy(full);
}

// A game HUD's per-frame shapes, live against a document laid out from
// scratch every step: world-anchored rows moved by translate() and hidden by
// visibility, a timer whose digits change width in a column flex bar that also
// holds a fixed toast, a timer in a fixed corner panel with an authored width,
// and a class toggled under a class-keyed sibling rule. Each of these takes a
// cheaper path than a full layout or repaint now (paint-level transforms and
// visibility, viewport-fixed locality, out-of-flow intrinsic boundaries,
// column-stretch independence, class-keyed sibling caching); the frames must
// not be able to tell.
void test_abi_incremental_hud_shapes() {
    const char* html =
        "<div class=root>"
        "<div class=top><span class=timer id=timer>01:11</span>"
        "<div class=toast id=toast>Found</div></div>"
        "<div class=panel id=panel><div class=list><div class=item><div class=head>"
        "<span class=title>Defeat the boss</span><span class=clock id=clock>02:29</span>"
        "</div></div></div></div>"
        "<div class=layer id=layer>layer</div>"
        "<div class=rows>"
        "<div class=anchor id=r0 style='visibility: hidden; transform: translate(0px, 0px)'><span class=num id=n0></span></div>"
        "<div class=anchor id=r1 style='visibility: hidden; transform: translate(0px, 0px)'><span class=num id=n1></span></div>"
        "<div class=anchor id=r2 style='visibility: hidden; transform: translate(0px, 0px)'><span class=num id=n2></span></div>"
        "</div>"
        "<div class=bottom><button class=slot id=slot>E</button></div>"
        "</div>";
    const char* css =
        "html,body{margin:0}"
        ".root{position:fixed;inset:0;display:flex;flex-direction:column;justify-content:space-between}"
        ".top{display:flex;justify-content:center;padding:12px 0}"
        ".timer{padding:10px 24px;font-size:20px;background:#223}"
        ".toast{position:fixed;top:48px;left:50%;transform:translateX(-50%);background:#334}"
        ".panel{position:fixed;top:88px;left:24px;width:280px;background:#111}"
        ".list{display:flex;flex-direction:column;gap:12px;padding:18px}"
        ".head{display:flex;justify-content:space-between;align-items:center;gap:8px}"
        ".clock{white-space:nowrap;color:gold}"
        ".layer{display:none}.layer.solo ~ div{display:none}"
        ".rows{position:absolute;inset:0;overflow:hidden}"
        ".anchor{position:absolute;width:1px;height:1px;transform-origin:0 0}"
        ".num{display:block;position:relative;margin-left:-150px;margin-top:-40px;width:300px;height:80px;"
        "line-height:80px;text-align:center}"
        ".slot{width:56px;height:56px}.slot.cooling{background:#555}";
    const auto cfg = config(1280, 720);
    weva_document_t live = weva_document_create(&cfg), full = weva_document_create(&cfg);
    for (weva_document_t doc : {live, full}) {
        CHECK(weva_document_add_css(doc, css, std::strlen(css)) == WEVA_OK);
        CHECK(weva_document_load_html(doc, html, std::strlen(html)) == WEVA_OK);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
    }
    const char* timers[] = {"01:11", "01:12", "01:20", "01:41", "10:00", "11:11"};
    const char* clocks[] = {"02:29", "02:28", "02:20", "01:59", "0:01", "12:34"};
    for (int step = 0; step < 48; ++step) {
        for (weva_document_t doc : {live, full}) {
            const auto q = [&](const char* s) { return weva_document_query(doc, s); };
            weva_element_set_text(doc, q("#timer"), timers[step % 6]);
            weva_element_set_text(doc, q("#clock"), clocks[(step / 2) % 6]);
            for (int r = 0; r < 3; ++r) {
                char id[8], nid[8], style[96], num[8];
                std::snprintf(id, sizeof id, "#r%d", r);
                std::snprintf(nid, sizeof nid, "#n%d", r);
                const bool shown = (step + r) % 4 != 0;
                if (shown) std::snprintf(style, sizeof style, "transform: translate(%dpx, %dpx) scale(1.%d, 1.%d1);",
                                         40 + step * 7 + r * 90, 300 - step * 3, step % 4, step % 4);
                else std::snprintf(style, sizeof style, "visibility: hidden; transform: translate(0px, 0px);");
                weva_element_set_attribute(doc, q(id), "style", style);
                std::snprintf(num, sizeof num, "%d", (step * 37 + r * 11) % 1000);
                if (shown) weva_element_set_text(doc, q(nid), num);
            }
            if (step % 5 == 0)
                weva_element_set_attribute(doc, q("#slot"), "class", step % 10 ? "slot cooling" : "slot");
            if (step == 30) weva_element_set_attribute(doc, q("#layer"), "class", "layer solo");
            if (step == 36) weva_element_set_attribute(doc, q("#layer"), "class", "layer");
        }
        // The full document lays out from nothing every step.
        weva_document_set_viewport(full, 1281, 720);
        weva_document_set_viewport(full, 1280, 720);
        CHECK(weva_document_update(live, 0) == WEVA_OK);
        CHECK(weva_document_update(full, 0) == WEVA_OK);
        const Frame a = capture(live), b = capture(full);
        if (a != b) std::printf("  hud shapes step %d: %s\n", step, a.diff(b).c_str());
        CHECK(a == b);
        for (const char* sel : {"#timer", "#clock", "#toast", "#panel", "#n0", "#n1", "#n2", "#slot"}) {
            double av[4] = {}, bv[4] = {};
            weva_element_bounds(live, weva_document_query(live, sel), &av[0], &av[1], &av[2], &av[3]);
            weva_element_bounds(full, weva_document_query(full, sel), &bv[0], &bv[1], &bv[2], &bv[3]);
            for (int k = 0; k < 4; ++k) {
                if (av[k] != bv[k]) std::printf("  hud shapes step %d %s axis %d: %g vs %g\n", step, sel, k, av[k], bv[k]);
                CHECK(av[k] == bv[k]);
            }
        }
        // A hit test over a moved row lands where the full document's does.
        CHECK(weva_document_element_at(live, 640, 70) != WEVA_ELEMENT_NONE ||
              weva_document_element_at(full, 640, 70) == WEVA_ELEMENT_NONE);
    }
    weva_document_destroy(live); weva_document_destroy(full);
}

// Paint-level geometry, live against a document laid out from scratch every
// step: keyframes on the individual transform properties (from none, through
// values, holding with fill), an absolute child whose containing block is the
// transformed card only while a transform property is set, a transition on
// `translate`, and damage numbers -- in-flow spans in one-pixel absolute
// anchors -- whose baselines move as text appears and fonts change, which no
// layout reads.
void test_abi_incremental_animated_transforms() {
    const char* html =
        "<div class=root>"
        "<div class=cards><div class=card id=c0><span class=badge id=b0>new</span><p>First card</p></div>"
        "<div class=card id=c1><p>Second</p></div></div>"
        "<div class=slide id=slide>slide</div>"
        "<div class=layer>"
        "<div class=anchor id=a0><span class=num id=n0></span></div>"
        "<div class=anchor id=a1><span class=num id=n1></span></div>"
        "</div>"
        "<div class=after id=after>after</div>"
        "</div>";
    const char* css =
        "html,body{margin:0}"
        ".root{position:relative;padding:20px}"
        ".cards{display:flex;gap:20px}"
        ".card{position:relative;flex:1;min-height:120px;background:#234}"
        ".card.open{animation:enter 0.6s linear both}"
        "@keyframes enter{0%{scale:0.7;translate:0px 30px;rotate:-3deg;opacity:0}"
        "50%{scale:1.05;translate:0px -4px;rotate:1deg;opacity:1}100%{scale:1;translate:0px 0px;rotate:0deg;opacity:1}}"
        ".card.gone{animation:none;scale:none;translate:none;rotate:none}"
        ".badge{position:absolute;right:4px;top:4px;background:gold}"
        ".slide{transition:translate 0.4s linear;translate:0px 0px;width:100px;background:#433}"
        ".slide.moved{translate:200px 10px}"
        ".layer{position:absolute;inset:0;overflow:hidden}"
        ".anchor{position:absolute;width:1px;height:1px;transform-origin:0 0}"
        ".num{display:block;position:relative;margin-left:-60px;margin-top:-20px;width:120px;height:40px;"
        "line-height:40px;text-align:center;white-space:nowrap}"
        ".after{height:30px;background:#333}";
    const auto cfg = config(800, 600);
    weva_document_t live = weva_document_create(&cfg), full = weva_document_create(&cfg);
    for (weva_document_t doc : {live, full}) {
        CHECK(weva_document_add_css(doc, css, std::strlen(css)) == WEVA_OK);
        CHECK(weva_document_load_html(doc, html, std::strlen(html)) == WEVA_OK);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
    }
    const char* sizes[] = {"14px", "22px", "14px", "30px", "18px"};
    for (int step = 0; step < 40; ++step) {
        for (weva_document_t doc : {live, full}) {
            const auto q = [&](const char* s) { return weva_document_query(doc, s); };
            if (step == 1) weva_element_set_attribute(doc, q("#c0"), "class", "card open");
            if (step == 3) weva_element_set_attribute(doc, q("#c1"), "class", "card open");
            if (step == 5) weva_element_set_attribute(doc, q("#slide"), "class", "slide moved");
            if (step == 20) weva_element_set_attribute(doc, q("#slide"), "class", "slide");
            if (step == 28) weva_element_set_attribute(doc, q("#c0"), "class", "card gone");
            for (int r = 0; r < 2; ++r) {
                char aid[8], nid[8], style[96], num[8], nstyle[48];
                std::snprintf(aid, sizeof aid, "#a%d", r);
                std::snprintf(nid, sizeof nid, "#n%d", r);
                std::snprintf(style, sizeof style, "transform: translate(%dpx, %dpx) scale(1.%d);",
                              100 + step * 9 + r * 200, 400 - step * 4, step % 5);
                weva_element_set_attribute(doc, q(aid), "style", style);
                if ((step + r) % 3 == 0) {
                    std::snprintf(num, sizeof num, "%d", (step * 53 + r * 7) % 2000);
                    weva_element_set_text(doc, q(nid), num);
                    std::snprintf(nstyle, sizeof nstyle, "font-size: %s;", sizes[(step + r) % 5]);
                    weva_element_set_attribute(doc, q(nid), "style", nstyle);
                }
                if (step % 11 == 7 + r) weva_element_set_text(doc, q(nid), "");
            }
        }
        weva_document_set_viewport(full, 801, 600);
        weva_document_set_viewport(full, 800, 600);
        CHECK(weva_document_update(live, 1.0 / 30) == WEVA_OK);
        CHECK(weva_document_update(full, 1.0 / 30) == WEVA_OK);
        const Frame a = capture(live), b = capture(full);
        if (a != b) std::printf("  animated transforms step %d: %s\n", step, a.diff(b).c_str());
        CHECK(a == b);
        for (const char* sel : {"#c0", "#c1", "#b0", "#slide", "#n0", "#n1", "#after"}) {
            double av[4] = {}, bv[4] = {};
            weva_element_bounds(live, weva_document_query(live, sel), &av[0], &av[1], &av[2], &av[3]);
            weva_element_bounds(full, weva_document_query(full, sel), &bv[0], &bv[1], &bv[2], &bv[3]);
            for (int k = 0; k < 4; ++k) {
                if (av[k] != bv[k]) std::printf("  animated transforms step %d %s axis %d: %g vs %g\n", step, sel, k, av[k], bv[k]);
                CHECK(av[k] == bv[k]);
            }
        }
        for (int y = 30; y < 200; y += 40)
            CHECK((weva_document_element_at(live, 120, y) == WEVA_ELEMENT_NONE) ==
                  (weva_document_element_at(full, 120, y) == WEVA_ELEMENT_NONE));
    }
    weva_document_destroy(live); weva_document_destroy(full);
}

// Text under an animated scale rasterizes at quantized sizes while it moves;
// once the animation settles it must be drawn exactly as the same text under
// the same scale with no animation at all. Positions only: the two documents'
// atlases were filled in different orders, so texture coordinates differ.
void test_abi_animated_scale_text_settles() {
    const char* html = "<div class=t id=t>Settle 0123456789</div><div class=u>Below</div>";
    const char* moving =
        "html,body{margin:0}.t{margin:40px;font-size:20px;animation:pop 0.3s linear both}"
        "@keyframes pop{0%{scale:0.5}60%{scale:1.7}100%{scale:1.5}}"
        ".u{font-size:14px;transition:scale 0.2s linear;scale:1}.u.big{scale:1.25}";
    const char* still = "html,body{margin:0}.t{margin:40px;font-size:20px;scale:1.5}.u{font-size:14px;scale:1.25}";
    const auto cfg = config(400, 300);
    weva_document_t a = weva_document_create(&cfg), b = weva_document_create(&cfg);
    CHECK(weva_document_add_css(a, moving, std::strlen(moving)) == WEVA_OK);
    CHECK(weva_document_add_css(b, still, std::strlen(still)) == WEVA_OK);
    for (weva_document_t d : {a, b}) {
        CHECK(weva_document_load_html(d, html, std::strlen(html)) == WEVA_OK);
        CHECK(weva_document_update(d, 0) == WEVA_OK);
    }
    weva_element_set_attribute(a, weva_document_query(a, ".u"), "class", "u big");
    weva_element_set_attribute(b, weva_document_query(b, ".u"), "class", "u big");
    for (int step = 0; step < 24; ++step) CHECK(weva_document_update(a, 1.0 / 30) == WEVA_OK);
    CHECK(weva_document_update(b, 1.0 / 30) == WEVA_OK);
    const auto positions = [](const Frame& f) {
        std::vector<float> out;
        for (const auto& d : f.draws)
            for (size_t v = 0; v + 1 < d.vertices.size(); v += 8) { out.push_back(d.vertices[v]); out.push_back(d.vertices[v + 1]); }
        return out;
    };
    const auto pa = positions(capture(a)), pb = positions(capture(b));
    CHECK(pa.size() == pb.size());
    CHECK(pa == pb);
    if (pa != pb) {
        for (size_t i = 0; i < std::min(pa.size(), pb.size()); ++i)
            if (pa[i] != pb[i]) { std::printf("  settle: position %zu %g vs %g\n", i, pa[i], pb[i]); break; }
    }
    weva_document_destroy(a); weva_document_destroy(b);
}

void test_abi_incremental_select_color_scopes() {
    const char* html = "<form id=f><select id=s multiple size=4>"
        "<option id=a value=a selected>Alpha</option><optgroup label=Group>"
        "<option id=b value=b>Beta</option><option id=c value=c>Charlie</option>"
        "</optgroup></select><div id=indicator>Inherited <span>inline <b>text</b></span></div>"
        "<div id=stable>stable <em>text</em></div><button id=other type=button>Other</button></form>";
    const char* base = "html,body{margin:0}select{display:block;width:230px;height:90px}"
        "option{height:25px}#indicator{color:red;border:2px solid currentColor;"
        "text-decoration:underline;text-shadow:1px 1px currentColor}"
        "#stable{color:purple}#f.tone #indicator{color:blue}";
    for (const char* dependency : {"", "option:checked + option{color:green;padding-left:14px}",
            "form:has(option[value=b]:checked) #indicator{color:green;padding:8px}"}) {
        const std::string css = std::string(base) + dependency;
        const auto cfg = config();
        const auto live = weva_document_create(&cfg), full = weva_document_create(&cfg);
        for (const auto doc : {live,full}) {
            weva_document_add_css(doc,css.data(),css.size());
            weva_document_load_html(doc,html,std::strlen(html));
            CHECK(weva_document_update(doc,0) == WEVA_OK);
        }
        for (int step=0;step<10;++step) {
            for (const auto doc : {live,full}) {
                const auto s = weva_document_query(doc,"#s");
                const auto f = weva_document_query(doc,"#f");
                switch (step) {
                    case 0: weva_element_set_value(doc,s,"b"); break;
                    case 1: weva_element_set_value(doc,s,"c"); break;
                    case 2: weva_element_set_attribute(doc,f,"class","tone"); break;
                    case 3: weva_element_set_value(doc,s,"a,b,c"); break;
                    case 4:
                        // Overlapping ancestor/descendant scopes, in reverse
                        // order, must see final inherited and sibling inputs.
                        weva_element_set_attribute(doc,weva_document_query(doc,"#indicator span"),"style","font-weight:bold");
                        weva_element_set_attribute(doc,f,"class","");
                        weva_element_set_value(doc,s,""); break;
                    case 5: weva_document_reset_form(doc,f); break;
                    case 6:
                        weva_document_set_focus(doc,s);
                        weva_document_try_text_input(doc,"b"); break;
                    case 7: weva_document_key(doc,WEVA_KEY_DOWN,WEVA_MOD_CTRL,1); break;
                    case 8:
                        // Input queues cannot retain an option removed before
                        // the frame that would consume its state version.
                        weva_element_set_value(doc,s,"b");
                        weva_element_remove(doc,weva_document_query(doc,"#b")); break;
                    case 9:
                        weva_document_load_html(doc,html,std::strlen(html));
                        weva_document_set_focus(doc,weva_document_query(doc,"#s")); break;
                }
            }
            weva_document_set_viewport(full,401,300); weva_document_set_viewport(full,400,300);
            CHECK(weva_document_update(live,0) == WEVA_OK); CHECK(weva_document_update(full,0) == WEVA_OK);
            const auto a=capture(live), b=capture(full);
            if (a != b) std::printf("  select color scope %s / %d: %s\n",dependency,step,a.diff(b).c_str());
            CHECK(a == b);
        }
        weva_document_destroy(live); weva_document_destroy(full);
    }
}

void test_abi_incremental_select_autoscroll() {
    for(bool nested : {false,true}) {
        AutoScrollDoc live,full;
        for(auto* d : {&live,&full}) {
            if(nested) {weva_element_set_scroll(d->doc,d->at("#outer"),0,30);d->update();}
            d->start();
        }
        for(int step=0;step<24;++step) {
            if(step==6) for(auto* d : {&live,&full})
                weva_element_set_attribute(d->doc,d->at("#outer"),"style","top:45px;width:230px");
            if(step==8) for(auto* d : {&live,&full})
                weva_element_set_attribute(d->doc,d->at("#s"),"style","height:80px");
            if(step==12) {
                for(auto* d : {&live,&full}) {
                    d->row(18);
                    const auto b=d->bounds("#s"); d->pointer(b.x+b.w/2,b.y-25);
                }
            }
            if(step==20) for(auto* d : {&live,&full}) weva_document_clear_pointer(d->doc);
            weva_document_set_viewport(full.doc,641,480);weva_document_set_viewport(full.doc,640,480);
            live.update(0.05);full.update(0.05);
            CHECK(live.scroll()==full.scroll()); CHECK(live.selected()==full.selected());
            const auto a=capture(live.doc),b=capture(full.doc);
            if(a!=b) std::printf("  autoscroll nested %d / %d: %s\n",nested,step,a.diff(b).c_str());
            CHECK(a==b);
        }
    }
}

void test_abi_incremental_text_autoscroll() {
    for(const char* kind : {"text","password","textarea"})for(bool nested : {false,true}){
        TextScrollDoc live(kind,nested),full(kind,nested);
        for(auto* d : {&live,&full}){
            if(nested){weva_element_set_scroll(d->doc,d->at("#outer"),0,20);d->update();}
            d->start(std::strcmp(kind,"textarea")==0?2:0);
        }
        for(int step=0;step<36;++step){
            for(auto* d : {&live,&full}){
                if(step==4)weva_element_set_attribute(d->doc,d->at("#outer"),"style","top:60px;width:240px");
                if(step==6)weva_element_set_attribute(d->doc,d->at("#f"),"style","width:140px;padding:3px;font-size:15px");
                if(step==18){const auto b=d->bounds();d->pointer(b.x-35,b.y-35);}
                if(step==30)weva_document_clear_pointer(d->doc);
            }
            weva_document_set_viewport(full.doc,641,480);weva_document_set_viewport(full.doc,640,480);
            live.update(0.05);full.update(0.05);
            CHECK(live.selection()==full.selection());CHECK(live.scroll()==full.scroll());
            const auto a=capture(live.doc),b=capture(full.doc);
            if(a!=b)std::printf("  text autoscroll %s nested %d / %d: %s\n",kind,nested,step,a.diff(b).c_str());
            CHECK(a==b);
        }
    }
}

void test_abi_incremental_direct_text() {
    // Text can change line structure, intrinsic sizing, :empty and selectors
    // outside its owner. Compare every step with a forced full layout, keeping
    // the same glyph history. Include old text buffers larger than SSO so an
    // unsafe retained view is visible under ASan.
    const char* html = "<main id=root><section id=area><div id=preceding>Before</div><div id=label>100</div>"
        "<span id=next>Following sibling</span><div id=mixed>prefix <b>ICON</b> suffix</div>"
        "<div id=hidden>hidden label</div><div id=bar></div></section>"
        "<aside>stable text <b>bold</b><span>more</span></aside>"
        "<aside>another stable region 0123456789 <b>bold</b><span>more</span></aside></main>";
    const std::string base = "html,body{margin:0}#area{width:240px}"
        "#label{width:45px;min-height:18px}#bar{width:80px;height:4px;background:red}"
        "#hidden{display:none}#mixed{width:150px}#next{color:blue}"
        "#label:empty{background:green}"
        "#mixed::before{content:'*'}";
    for (const char* layout : {"", "#area{display:flex;flex-wrap:wrap;gap:4px}",
            "#area{display:grid;grid-template-columns:auto 1fr}",
            "#area{display:inline-block;width:auto}#label{width:auto}",
            "#area{display:table}#label,#mixed{display:table-cell}",
            "#label{display:contents}", "#root:has(#label:empty) aside{color:purple}",
            "#area>div:nth-child(2 of :not(:empty)){color:purple}",
            "#area>div:nth-last-child(4 of :not(:empty)){color:green}"}) {
        // Filtered-rank cases must stand alone: an unrelated '+' rule would
        // already disable the match cache and mask their own classification.
        const std::string css = base + layout + (std::strstr(layout,"nth-") ? "" :
            "#label:empty + #next{font-size:22px}");
        const auto cfg = config();
        const auto live = weva_document_create(&cfg), full = weva_document_create(&cfg);
        for (const auto doc : {live,full}) {
            weva_document_add_css(doc,css.data(),css.size());
            weva_document_load_html(doc,html,std::strlen(html));
            CHECK(weva_document_update(doc,0) == WEVA_OK);
        }
        for (int step=0;step<15;++step) {
            weva_stats prior_stats{};
            weva_document_stats(live, &prior_stats);
            size_t old_count = 0;
            const auto* old_versions = weva_document_draw_versions(live,&old_count);
            const std::vector<uint64_t> before(old_versions,old_versions+old_count);
            for (const auto doc : {live,full}) {
                const auto label = weva_document_query(doc,"#label");
                switch (step) {
                    case 0: weva_element_set_text(doc,label,"99"); break;
                    case 1: weva_element_set_text(doc,label,""); break;
                    case 2: weva_element_set_text(doc,label,"a long changing label that wraps onto several lines"); break;
                    case 3: weva_element_set_text(doc,label,"8"); break;
                    case 4:
                        weva_element_set_text(doc,label,"intermediate");
                        weva_element_set_text(doc,label,"7");
                        weva_element_set_style(doc,weva_document_query(doc,"#bar"),"width","37px"); break;
                    case 5:
                        weva_element_set_text(doc,weva_document_query(doc,"#mixed"),"replacement beside the preserved icon");
                        weva_element_set_attribute(doc,weva_document_query(doc,"#area"),"style","font-size:19px"); break;
                    case 6: weva_element_set_text(doc,weva_document_query(doc,"#hidden"),"new hidden text"); break;
                    case 7: weva_element_set_style(doc,weva_document_query(doc,"#hidden"),"display","block"); break;
                    case 8: weva_element_set_text(doc,weva_document_query(doc,"#mixed"),""); break;
                    case 9:
                        weva_element_set_text(doc,label,"queued then removed");
                        weva_element_remove(doc,label); break;
                    case 10:
                        weva_element_set_text(doc,weva_document_query(doc,"#mixed"),"queued then replaced");
                        weva_element_set_html(doc,weva_document_query(doc,"#area"),"<div id=label>new element</div>",
                                              std::strlen("<div id=label>new element</div>")); break;
                    case 11:
                        weva_element_set_text(doc,label,"queued before reload");
                        weva_document_load_html(doc,html,std::strlen(html)); break;
                    case 12:
                        weva_element_set_text(doc,label,"queued before viewport change");
                        weva_document_set_viewport(doc,420,320); break;
                    case 13: weva_element_set_text(doc,label,"100"); break;
                    case 14: weva_element_set_text(doc,label,"100"); break;
                }
            }
            const int width = step >= 12 ? 420 : 400, height = step >= 12 ? 320 : 300;
            weva_document_set_viewport(full,width+1,height); weva_document_set_viewport(full,width,height);
            CHECK(weva_document_update(live,0) == WEVA_OK); CHECK(weva_document_update(full,0) == WEVA_OK);
            if (step == 0) {
                weva_stats current_stats{};
                weva_document_stats(live, &current_stats);
                CHECK(current_stats.cascade_elements == prior_stats.cascade_elements);
            }
            const auto a=capture(live), b=capture(full);
            if (a != b) std::printf("  direct text %s / %d: %s\n",layout,step,a.diff(b).c_str());
            CHECK(a == b);
            if (step == 0 && !*layout) {
                size_t count = 0, reused = 0;
                const auto* versions = weva_document_draw_versions(live,&count);
                for (size_t i=0;i<count;++i)
                    if (std::find(before.begin(),before.end(),versions[i]) != before.end()) ++reused;
                CHECK(reused > 0 && reused < count);
            }
        }
        weva_document_destroy(live); weva_document_destroy(full);
    }
}


void test_abi_incremental_bindings() {
    const char* html = "<main id=root><section id=area><div id=before>before</div>"
        "<div id=label>{{ Label }}</div><span id=after>after</span>"
        "<div id=mixed>prefix <b>{{ Bold }}</b> {{ Suffix }}</div>"
        "<div id=hidden>{{ Hidden }}</div><div id=bar style='width:{{ Width }}px'></div>"
        "<button id=button disabled='{{ Disabled }}' data-class-hot='Hot'>Use</button></section>"
        "<div id=list><template data-each='Items as item' data-key='Id'>"
        "<div class=row><span>{{ item.Name }}</span><input value='{{ item.Name }}'></div>"
        "</template></div><aside>unchanged region <b>bold</b> more unchanged text</aside></main>";
    const std::string base = "html,body{margin:0}#area{width:240px}#label{width:45px;min-height:18px}"
        "#hidden{display:none}#mixed{width:150px}#bar{height:4px;background:red}"
        "#label:empty{background:green}button:disabled{color:gray}.hot{background:orange}";
    for (const char* layout : {"", "#area{display:flex;flex-wrap:wrap;gap:4px}",
            "#area{display:grid;grid-template-columns:auto 1fr}",
            "#area{display:inline-block;width:auto}#label{width:auto}",
            "#label{display:contents}", "#root:has(#label:empty) aside{color:purple}",
            "#area>div:nth-last-child(3 of :not(:empty)){color:green}",
            "#area>div:nth-last-child(3 of [style*='37']){color:purple}"}) {
        const std::string css = base + layout;
        const auto cfg = config();
        const auto live = weva_document_create(&cfg), full = weva_document_create(&cfg);
        IncrementalBindingData data;
        data.values = {{"Label","100"},{"Bold","ICON"},{"Suffix","suffix"},{"Hidden","hidden"},
            {"Width","80"},{"Disabled","false"},{"Hot","false"},
            {"Items.0.Id","a"},{"Items.0.Name","first"},{"Items.1.Id","b"},{"Items.1.Name","second"}};
        weva_binding_source source{&data, &IncrementalBindingData::read, &IncrementalBindingData::count};
        for (const auto doc : {live, full}) {
            weva_document_add_css(doc, css.data(), css.size());
            weva_document_load_html(doc, html, std::strlen(html));
            weva_document_set_binding_source(doc, &source);
            weva_document_refresh_bindings(doc);
            CHECK(weva_document_update(doc, 0) == WEVA_OK);
        }
        for (int step = 0; step < 19; ++step) {
            size_t old_count = 0;
            const auto* old = weva_document_draw_versions(live, &old_count);
            const std::vector<uint64_t> before(old, old + old_count);
            switch (step) {
                case 0: data.values["Label"] = "101"; break;
                case 1: data.values["Label"] = ""; break;
                case 2: data.values["Label"] = std::string(140, 'w'); break;
                case 3: data.values["Label"] = "8"; data.values["Width"] = "37"; break;
                case 4: data.values["Bold"] = "new icon"; data.values["Suffix"] = "new suffix"; break;
                case 5: data.values["Disabled"] = "true"; data.values["Hot"] = "true"; break;
                case 6: data.values["Hidden"] = "new hidden text"; break;
                case 7: data.values["Items.0.Name"] = "renamed row"; break;
                case 8: data.rows = 0; break;
                case 9: data.rows = 2; break;
                case 10: std::swap(data.values["Items.0.Id"], data.values["Items.1.Id"]); break;
                case 11: data.values["Label"] = "queued then removed"; break;
                case 12: data.values["Width"] = "38"; break;
                case 13: data.values["Bold"] = "queued before reload"; break;
                case 14: data.values["Width"] = "39"; break;
                case 15: data.values["Disabled"] = "false"; data.values["Hot"] = "false"; break;
                case 16: data.values["Items.0.Id"] = "replacement"; break;
                case 17: data.values["Label"] = "100"; break;
                case 18: break;
            }
            for (const auto doc : {live, full}) {
                const int changed = weva_document_refresh_bindings(doc);
                if (step == 18) CHECK(changed == 0);
                if (step == 6) weva_element_set_style(doc, weva_document_query(doc,"#hidden"), "display", "block");
                if (step == 11) weva_element_remove(doc, weva_document_query(doc,"#label"));
                if (step == 12) {
                    const char* fragment = "<div id=label>{{ Label }}</div><div id=bar style='width:{{ Width }}px'></div>";
                    weva_element_set_html(doc, weva_document_query(doc,"#area"), fragment, std::strlen(fragment));
                    weva_document_refresh_bindings(doc);
                }
                if (step == 13) {
                    weva_document_load_html(doc, html, std::strlen(html));
                    weva_document_refresh_bindings(doc);
                }
                if (step == 14) weva_document_set_viewport(doc, 420, 320);
                // Two structural refreshes before one update must also forget
                // removed controls/templates before allocator address reuse.
                if (step == 16) {
                    data.rows = 0; weva_document_refresh_bindings(doc);
                    data.rows = 2; weva_document_refresh_bindings(doc);
                }
            }
            const int width = step >= 14 ? 420 : 400, height = step >= 14 ? 320 : 300;
            weva_document_set_viewport(full, width+1, height); weva_document_set_viewport(full, width, height);
            CHECK(weva_document_update(live, 0) == WEVA_OK);
            CHECK(weva_document_update(full, 0) == WEVA_OK);
            const auto a = capture(live), b = capture(full);
            if (a != b) {
                std::printf("  binding %s / %d: %s\n", layout, step, a.diff(b).c_str());
                for (const char* sel : {"#area","#list","#list>.row", "#list>.row span"}) {
                    for (auto doc : {live, full}) { double x,y,w,h; weva_element_bounds(doc,weva_document_query(doc,sel),&x,&y,&w,&h);
                        std::printf("%s %s %g %g %g %g\n",doc == live ? "live" : "full",sel,x,y,w,h); }
                }
            }
            CHECK(a == b);
            if (step == 0 && !*layout) {
                size_t count = 0, reused = 0;
                const auto* versions = weva_document_draw_versions(live, &count);
                for (size_t i=0; i<count; ++i)
                    if (std::find(before.begin(), before.end(), versions[i]) != before.end()) ++reused;
                CHECK(reused > 0 && reused < count);
            }
            if (step == 18) {
                const auto serial = weva_document_draw_serial(live);
                CHECK(weva_document_refresh_bindings(live) == 0);
                CHECK(weva_document_update(live, 0) == WEVA_OK);
                CHECK(weva_document_draw_serial(live) == serial);
            }
        }
        weva_document_destroy(live); weva_document_destroy(full);
    }
}


void test_abi_incremental_caret_reuse() {
    const char* html = "<main><input id=a value='a long starting value'><input id=b value=second>"
        "<textarea id=t>first line\nsecond line\nthird line</textarea></main>"
        "<aside>unchanged HUD <strong>100 HEALTH</strong></aside>"
        "<aside>unchanged inventory <b>WOOD 24</b><span>STONE 12</span></aside>";
    const char* css = "html,body{margin:0}input{display:block;width:100px;height:24px}"
        "textarea{width:160px;height:40px}aside{background:#345;color:white}"
        "input:focus{border-color:red}textarea:focus{color:blue}";
    const auto cfg = config();
    const auto live = weva_document_create(&cfg), full = weva_document_create(&cfg);
    for (const auto doc : {live,full}) {
        weva_document_add_css(doc,css,std::strlen(css));
        weva_document_load_html(doc,html,std::strlen(html));
        weva_document_update(doc,0);
        weva_document_set_focus(doc,weva_document_query(doc,"#a"));
        weva_document_update(doc,0);
    }
    for (int step=0; step<13; ++step) {
        size_t old_count=0;
        const auto* old=weva_document_draw_versions(live,&old_count);
        const std::vector<uint64_t> before(old,old+old_count);
        for (const auto doc : {live,full}) {
            switch(step) {
                case 0: break; // blink without a DOM/style mutation
                case 1: weva_document_select_all(doc); break;
                case 2: weva_document_try_text_input(doc,"replacement"); break;
                case 3: weva_element_set_selection(doc,weva_document_query(doc,"#a"),2,6); break;
                case 4: weva_document_set_composition(doc,"composing",0,9); break;
                case 5: weva_document_set_composition(doc,"composing",2,5); break;
                case 6: weva_document_commit_composition(doc,"done"); break;
                case 7: weva_document_undo(doc); break;
                case 8: weva_document_redo(doc); break;
                case 9: weva_document_set_focus(doc,weva_document_query(doc,"#b")); break;
                case 10: weva_document_set_focus(doc,weva_document_query(doc,"#t")); break;
                case 11: weva_document_select_all(doc); break;
                case 12: weva_document_set_focus(doc,WEVA_ELEMENT_NONE); break;
            }
        }
        weva_document_set_viewport(full,401,300); weva_document_set_viewport(full,400,300);
        const double dt = step == 0 ? 0.55 : 0;
        weva_document_update(live,dt); weva_document_update(full,dt);
        const auto a=capture(live), b=capture(full);
        if (a != b) std::printf("  caret reuse %d: %s\n",step,a.diff(b).c_str());
        CHECK(a == b);
        if (step <= 1 || step == 9) {
            size_t count=0, reused=0;
            const auto* versions=weva_document_draw_versions(live,&count);
            for(size_t i=0;i<count;++i)
                if(std::find(before.begin(),before.end(),versions[i])!=before.end()) ++reused;
            CHECK(reused > 0 && reused < count);
        }
    }
    weva_document_destroy(live); weva_document_destroy(full);
}


void test_abi_incremental_keyed_reorder() {
    const char* html = "<main><div id=list><template data-each='Items as item' data-key='Id'>"
        "<section class=row id='row-{{ item.Id }}'><span>{{ item.Name }}</span>"
        "<input id='edit-{{ item.Id }}' value=original></section></template></div></main>"
        "<aside>unchanged HUD <b>health 100</b><p>mission one</p><p>mission two</p>"
        "<p>mission three</p><p>mission four</p><p>mission five</p><p>mission six</p></aside>";
    const std::string base = "html,body{margin:0}#list{height:80px;width:300px;overflow:auto}"
        ".row{height:40px;display:flex}input{width:100px}aside{background:#345;color:white}";
    for (const char* extra : {"", ".row:nth-child(2){color:red}",
            "#list:has(#row-b:first-of-type){color:green}",
            ".row:nth-last-child(1 of [data-weva-index='0']){color:purple}",
            "#list{display:grid;grid-template-columns:1fr 1fr}",
            "#list{height:auto}.row{height:auto}", ".row{position:relative}input{position:absolute}"}) {
        const auto cfg = config();
        const auto live=weva_document_create(&cfg), full=weva_document_create(&cfg);
        IncrementalBindingData data;
        data.values = {{"Items.0.Id","a"},{"Items.0.Name","first"},{"Items.1.Id","b"},{"Items.1.Name","second"}};
        weva_binding_source source{&data,&IncrementalBindingData::read,&IncrementalBindingData::count};
        const auto css=base+extra;
        for(auto doc : {live,full}) {
            weva_document_add_css(doc,css.data(),css.size());
            weva_document_load_html(doc,html,std::strlen(html));
            weva_document_set_binding_source(doc,&source);
            weva_document_refresh_bindings(doc); weva_document_update(doc,0);
            weva_document_set_focus(doc,weva_document_query(doc,"#edit-a"));
            weva_document_select_all(doc); weva_document_try_text_input(doc,"edited");
            weva_document_update(doc,0);
        }
        const auto handle=weva_document_query(live,"#edit-a");
        for(int step=0;step<20;++step) {
            size_t old_count=0; const auto* old=weva_document_draw_versions(live,&old_count);
            const std::vector<uint64_t> before(old,old+old_count);
            std::swap(data.values["Items.0.Id"],data.values["Items.1.Id"]);
            std::swap(data.values["Items.0.Name"],data.values["Items.1.Name"]);
            for(auto doc : {live,full}) {
                CHECK(weva_document_refresh_bindings(doc)>0);
                CHECK(weva_document_refresh_bindings(doc)==0);
            }
            weva_document_set_viewport(full,401,300); weva_document_set_viewport(full,400,300);
            weva_document_update(live,0); weva_document_update(full,0);
            weva_element_t ordered[2];
            CHECK(weva_document_query_all(live,"#list > .row",ordered,2)==2);
            const auto first=weva_document_query(live,("#row-"+data.values["Items.0.Id"]).c_str());
            CHECK(ordered[0]==first);
            CHECK(weva_document_query(live,"#list > .row")==first);
            CHECK(weva_document_query(live,"#edit-a")==handle);
            CHECK(weva_document_focus(live)==handle);
            char value[32]; weva_element_value(live,handle,value,sizeof(value));
            CHECK(std::strcmp(value,"edited")==0);
            const auto a=capture(live),b=capture(full);
            if(a!=b) std::printf("keyed reorder %s step %d: %s\n",extra,step,a.diff(b).c_str());
            CHECK(a==b);
            if(!*extra) {
                size_t count=0,reused=0; const auto* versions=weva_document_draw_versions(live,&count);
                for(size_t i=0;i<count;++i) if(std::find(before.begin(),before.end(),versions[i])!=before.end()) ++reused;
                CHECK(reused>0 && reused<count);
            }
        }
        CHECK(weva_document_undo(live)==1);
        char value[32]; weva_element_value(live,handle,value,sizeof(value));
        CHECK(std::strcmp(value,"original")==0);
        // Duplicate identities deliberately retain the conservative rebuild.
        data.values["Items.0.Id"]=data.values["Items.1.Id"]="duplicate";
        weva_document_refresh_bindings(live); weva_document_update(live,0);
        CHECK(weva_document_focus(live)==WEVA_ELEMENT_NONE);
        weva_document_destroy(live); weva_document_destroy(full);
    }
}

void test_abi_incremental_container_queries() {
    const char* html="<div id=outer style='width:{{ Width }}px'><div id=inner><div id=item>value</div></div></div>"
        "<aside>Stable HUD <b>100</b></aside>";
    const char* css="html,body{margin:0}#outer{container-type:inline-size;max-width:100%}"
        "#inner{container-type:inline-size;width:100px}#item{width:40px;height:10px;background:red}"
        "aside{background:blue;height:30px}"
        "@container (width>=300px){#inner{width:300px}#item{height:35px;background:green}"
        "#item::after{content:'';display:block;height:5px;background:yellow}}";
    const auto cfg=config();
    const auto live=weva_document_create(&cfg);
    IncrementalBindingData data; data.values={{"Width","400"}};
    weva_binding_source source{&data,&IncrementalBindingData::read,&IncrementalBindingData::count};
    CHECK(weva_document_add_css(live,css,std::strlen(css))==WEVA_OK);
    CHECK(weva_document_load_html(live,html,std::strlen(html))==WEVA_OK);
    weva_document_set_binding_source(live,&source);
    int viewport=400;
    for (int step=0;step<10;++step) {
        data.values["Width"]=step%2 ? "250" : "400";
        if (step==4) viewport=200;
        if (step==6) viewport=400;
        weva_document_set_viewport(live,viewport,300);
        CHECK(weva_document_refresh_bindings(live)>=0);
        CHECK(weva_document_update(live,0)==WEVA_OK);
        double x,y,w,h;
        CHECK(weva_element_bounds(live,weva_document_query(live,"#item"),&x,&y,&w,&h)==WEVA_OK);
        CHECK(std::fabs(h-((step%2==0 && viewport>=300) ? 35 : 10))<1e-6);
        const auto frame=capture(live);
        const auto fresh_cfg=config(viewport,300);
        const auto fresh=weva_document_create(&fresh_cfg);
        weva_document_add_css(fresh,css,std::strlen(css));
        weva_document_load_html(fresh,html,std::strlen(html));
        weva_document_set_binding_source(fresh,&source);
        weva_document_refresh_bindings(fresh);
        CHECK(weva_document_update(fresh,0)==WEVA_OK);
        const auto expected=capture(fresh);
        if (frame!=expected) std::printf("container step %d: %s\n",step,frame.diff(expected).c_str());
        CHECK(frame==expected);
        weva_document_destroy(fresh);
        const auto serial=weva_document_draw_serial(live);
        CHECK(weva_document_update(live,0)==WEVA_OK);
        CHECK(weva_document_draw_serial(live)==serial);
    }
    // Replacing the sheet changes query indices and must retire the old input set.
    const char* replacement="#outer{container-type:inline-size;width:400px}#item{height:11px}"
        "@container (width < 300px){#item{height:27px}}";
    CHECK(weva_document_set_css(live,replacement,std::strlen(replacement))==WEVA_OK);
    CHECK(weva_document_update(live,0)==WEVA_OK);
    double x,y,w,h;
    CHECK(weva_element_bounds(live,weva_document_query(live,"#item"),&x,&y,&w,&h)==WEVA_OK);
    CHECK(std::fabs(h-27)<1e-6); // Last bound Width is 250; inner no longer a container.
    const auto outer=weva_document_query(live,"#outer");
    for (int i=0;i<5;++i) {
        CHECK(weva_element_remove(live,weva_document_query(live,"#inner"))==WEVA_OK);
        CHECK(weva_document_update(live,0)==WEVA_OK);
        const char* child="<div id=inner><div id=item>replacement</div></div>";
        CHECK(weva_element_append_html(live,outer,child,std::strlen(child))!=WEVA_ELEMENT_NONE);
        CHECK(weva_document_update(live,0)==WEVA_OK);
        CHECK(weva_element_bounds(live,weva_document_query(live,"#item"),&x,&y,&w,&h)==WEVA_OK);
        CHECK(std::fabs(h-27)<1e-6);
    }
    const char* named="#outer{container-type:inline-size}#item{height:11px}"
        "@container Hud (width < 300px){#item{height:27px}}";
    CHECK(weva_document_set_css(live,named,std::strlen(named))==WEVA_OK);
    for (const char* name : {"none","Hud","hud","Hud"}) {
        CHECK(weva_element_set_style(live,outer,"container-name",name)==WEVA_OK);
        CHECK(weva_document_update(live,0)==WEVA_OK);
        CHECK(weva_element_bounds(live,weva_document_query(live,"#item"),&x,&y,&w,&h)==WEVA_OK);
        CHECK(std::fabs(h-(std::strcmp(name,"Hud")==0 ? 27 : 11))<1e-6);
    }
    const char* relative="html{font-size:20px}#outer{container-type:inline-size;font-size:25px}"
        "#item{height:11px}@container (width:10em) and (width:12.5rem){#item{height:31px}}";
    CHECK(weva_document_set_css(live,relative,std::strlen(relative))==WEVA_OK);
    CHECK(weva_document_update(live,0)==WEVA_OK);
    CHECK(weva_element_bounds(live,weva_document_query(live,"#item"),&x,&y,&w,&h)==WEVA_OK);
    CHECK(std::fabs(h-31)<1e-6);
    weva_document_destroy(live);
}


void test_abi_inline_fragment_bounds() {
    const auto cfg = config();
    auto doc = weva_document_create(&cfg);
    const char* html = "<div id=outer><span id=wrapper><span id=nested><span id=block>"
        "<span id=overflow></span></span></span></span></div>";
    const char* css = "html,body{margin:0}#outer{width:300px}#block{display:block;height:10px}"
        "#overflow{display:block;width:500px;height:80px}";
    CHECK(weva_document_add_css(doc, css, std::strlen(css)) == WEVA_OK);
    CHECK(weva_document_load_html(doc, html, std::strlen(html)) == WEVA_OK);
    for (int step = 0; step < 6; ++step) {
        const double expected = step % 2 ? 200 : 300;
        CHECK(weva_element_set_style(doc, weva_document_query(doc,"#outer"), "width",
            step % 2 ? "200px" : "300px") == WEVA_OK);
        CHECK(weva_document_update(doc, 0) == WEVA_OK);
        for (const char* selector : {"#wrapper", "#nested", "#block"}) {
            double x, y, w, h;
            CHECK(weva_element_bounds(doc, weva_document_query(doc,selector), &x,&y,&w,&h) == WEVA_OK);
            CHECK(std::fabs(x) < 1e-6 && std::fabs(y) < 1e-6);
            CHECK(std::fabs(w-expected) < 1e-6 && std::fabs(h-10) < 1e-6);
        }
    }
    CHECK(weva_element_set_style(doc, weva_document_query(doc,"#block"), "width", "100px") == WEVA_OK);
    CHECK(weva_element_set_style(doc, weva_document_query(doc,"#block"), "position", "relative") == WEVA_OK);
    CHECK(weva_element_set_style(doc, weva_document_query(doc,"#block"), "left", "20px") == WEVA_OK);
    CHECK(weva_element_set_style(doc, weva_document_query(doc,"#block"), "top", "15px") == WEVA_OK);
    CHECK(weva_document_update(doc, 0) == WEVA_OK);
    for (const char* selector : {"#wrapper", "#nested"}) {
        double x, y, w, h;
        CHECK(weva_element_bounds(doc,weva_document_query(doc,selector),&x,&y,&w,&h) == WEVA_OK);
        CHECK(std::fabs(x) < 1e-6 && std::fabs(y) < 1e-6);
        CHECK(std::fabs(w-200) < 1e-6 && std::fabs(h-10) < 1e-6);
    }
    CHECK(weva_element_set_style(doc,weva_document_query(doc,"#block"),"height","0px") == WEVA_OK);
    CHECK(weva_document_update(doc,0) == WEVA_OK);
    double x,y,w,h;
    CHECK(weva_element_bounds(doc,weva_document_query(doc,"#wrapper"),&x,&y,&w,&h) == WEVA_OK);
    CHECK(w == 0 && h == 0); // Empty continuations do not enlarge client bounds.
    weva_document_destroy(doc);
}

void test_abi_incremental_modal_layout() {
    {
        const auto cfg = config();
        const auto live = weva_document_create(&cfg), full = weva_document_create(&cfg);
        const char* markup = "<section id=panel><p id=text>Health</p><div id=popup popover=manual>Menu</div></section>"
            "<aside id=other>Other</aside><dialog id=modal><button>Confirm</button></dialog>";
        const char* sheet = "#panel{position:absolute;left:0;top:0;width:150px;height:200px;background:blue}"
            "#other{position:absolute;right:0;top:0;width:80px;height:90px;background:green}"
            "#popup{left:180px;top:10px;right:auto;bottom:auto;margin:0;width:70px;height:50px}"
            "dialog{left:180px;top:90px;width:150px;height:100px;margin:0}";
        for (auto d : {live, full}) {
            weva_document_add_css(d, sheet, std::strlen(sheet));
            weva_document_load_html(d, markup, std::strlen(markup));
            weva_document_update(d, 0);
            weva_element_show_popover(d, weva_document_query(d, "#popup"));
            weva_document_update(d, 0);
        }
        for (int step=0; step<6; ++step) {
            for (auto d : {live, full}) {
                const auto modal = weva_document_query(d, "#modal");
                if (step % 2 == 0) weva_element_show_dialog(d, modal, 1);
                else weva_element_close_dialog(d, modal);
                if (step == 2 || step == 4)
                    weva_element_set_style(d, weva_document_query(d, "#panel"), "content-visibility", step == 2 ? "hidden" : "visible");
                if (step == 4) weva_element_set_text(d, weva_document_query(d, "#text"), "Updated health");
            }
            weva_document_set_viewport(full, 401, 300); weva_document_set_viewport(full, 400, 300);
            weva_document_update(live, 0); weva_document_update(full, 0);
            CHECK(capture(live) == capture(full));
        }
        weva_document_destroy(live); weva_document_destroy(full);
    }
    const char* html = "<main><section id=panel><p>Retained health</p><p>Inventory</p>"
        "<div id=inner><b>supplies</b><p>quest one</p><p>quest two</p></div></section>"
        "<aside id=other>Other panel</aside><dialog id=modal><form><p>Settings</p>"
        "<input id=field value=original><button id=close>Close</button></form></dialog></main>";
    const std::string base = "html,body{margin:0;width:100%;height:100%}main{width:100%;height:100%}"
        "#panel{position:absolute;left:10px;top:10px;width:160px;height:160px;background:#235;color:white}"
        "#other{position:absolute;right:10px;bottom:10px;width:80px;height:30px;background:#654}"
        "dialog{position:absolute;left:180px;top:20px;width:180px;padding:10px}input{width:130px}";
    for (const char* extra : {"", "main{position:relative}", "#inner{position:relative;left:4px}",
            "main{transform:translate(3px,4px)}", "main{opacity:.7;overflow:hidden}",
            "main:has(dialog[open]){padding:12px}", "main:has(dialog[open]){opacity:.6}",
            "#panel{overflow:auto}#inner{height:280px}",
            "#panel:before{content:'prefix'}", "main{counter-reset:n}#panel{counter-increment:n}",
            "dialog::backdrop{position:static}", "#inner{position:sticky;top:0}",
            "main{display:flex}", "#panel{anchor-name:--panel}",
            "main{filter:opacity(.8)}"}) {
        const auto cfg=config(); const auto live=weva_document_create(&cfg), full=weva_document_create(&cfg);
        const auto css=base+extra;
        for(auto doc:{live,full}) {
            CHECK(weva_document_add_css(doc,css.data(),css.size())==WEVA_OK);
            CHECK(weva_document_load_html(doc,html,std::strlen(html))==WEVA_OK);
            CHECK(weva_document_update(doc,0)==WEVA_OK);
        }
        for(int step=0;step<24;++step) {
            size_t old_count=0; const auto* old=weva_document_draw_versions(live,&old_count);
            std::vector<uint64_t> previous(old,old+old_count);
            for(auto doc:{live,full}) {
                auto modal=weva_document_query(doc,"#modal");
                if(step%2==0) { weva_element_show_dialog(doc,modal,1); weva_document_set_focus(doc,weva_document_query(doc,"#field")); }
                else { weva_element_close_dialog(doc,modal); weva_document_set_focus(doc,WEVA_ELEMENT_NONE); }
                if(step==2 && std::strstr(extra,"overflow:auto"))
                    weva_element_set_scroll(doc,weva_document_query(doc,"#panel"),0,35);
                if(step==8) weva_element_set_style(doc,weva_document_query(doc,"#panel"),"color","#ffcc00");
                if(step==12) weva_element_set_style(doc,weva_document_query(doc,"#panel"),"width","170px");
                if(step==16) weva_element_set_text(doc,weva_document_query(doc,"#other"),"changed");
            }
            weva_document_set_viewport(full,401,300); weva_document_set_viewport(full,400,300);
            const auto serial_before_geometry = weva_document_draw_serial(live);
            const Frame before_geometry = capture(live);
            CHECK(weva_document_update_geometry(live)==WEVA_OK);
            CHECK(weva_document_update_geometry(live)==WEVA_OK);
            CHECK(weva_document_draw_serial(live)==serial_before_geometry);
            CHECK(capture(live)==before_geometry);
            CHECK(weva_document_update(live,0)==WEVA_OK); CHECK(weva_document_update(full,0)==WEVA_OK);
            auto a=capture(live),b=capture(full);
            if(a!=b) std::printf("modal layout %s step %d: %s\n",extra,step,a.diff(b).c_str());
            CHECK(a==b);
            if(!*extra && step>2 && step<8) {
                size_t count=0,reused=0; const auto* versions=weva_document_draw_versions(live,&count);
                for(size_t i=0;i<count;++i) if(std::find(previous.begin(),previous.end(),versions[i])!=previous.end()) ++reused;
                CHECK(reused>0);
                if(step%2==0) CHECK(reused<count);
            }
            if (step == 5 || step == 19) {
                // A retained HUD must remain addressable by later incremental
                // changes after the modal's boxes have been removed/recycled.
                for (auto doc : {live, full}) {
                    weva_element_set_style(doc, weva_document_query(doc, "#inner"), "width", step == 5 ? "65px" : "110px");
                    weva_element_set_text(doc, weva_document_query(doc, "#other"), step == 5 ? "HUD after close" : "HUD updated again");
                }
                weva_document_set_viewport(full,401,300); weva_document_set_viewport(full,400,300);
                weva_document_update(live,0); weva_document_update(full,0);
                CHECK(capture(live)==capture(full));
            }
        }
        weva_document_destroy(live); weva_document_destroy(full);
    }
}

void test_abi_incremental_has_range_scopes() {
    const char* html = "<form id=f><input id=n type=number min=1 max=10 value=5>"
        "<div id=label>Inherited <span id=child>inline <b>text</b></span></div>"
        "<div id=stable>Stable sibling</div></form><aside id=after>Following sibling</aside>";
    const char* base = "html,body{margin:0}form{--tone:green;color:green}"
        "input{display:block;width:180px;height:24px}#label{border:2px solid currentColor}"
        "#stable{color:purple}form.custom{--tone:purple}";
    for (const char* dependency : {
            "form:has(:out-of-range){background-color:red}",
            "form:has(:out-of-range){color:red}",
            "form:has(:out-of-range){--tone:red}#label{color:var(--tone)}",
            "form:has(:out-of-range) span{color:red;font-weight:bold}",
            "form:has(:out-of-range)+aside{color:red;padding:8px}",
            ":is(form:has(:out-of-range),aside) span{color:red}",
            "form:not(:has(:out-of-range)){color:red}",
            "form:invalid{background-color:red}",
            "form:invalid{color:red}",
            "form:invalid{--tone:red}#label{color:var(--tone)}",
            "form:invalid span{color:red;font-weight:bold}",
            "form:invalid+aside{color:red;padding:8px}",
            ":is(form:invalid,aside) span{color:red}",
            "form:valid{color:red}",
            "form:has(:invalid){color:red}"}) {
        const std::string original = std::string(base) + dependency;
        std::string current = original;
        const auto cfg = config();
        const auto live = weva_document_create(&cfg), full = weva_document_create(&cfg);
        for (const auto doc : {live, full}) {
            CHECK(weva_document_set_css(doc,current.data(),current.size()) == WEVA_OK);
            CHECK(weva_document_load_html(doc,html,std::strlen(html)) == WEVA_OK);
            CHECK(weva_document_update(doc,0) == WEVA_OK);
        }
        for (int step=0;step<15;++step) {
            if (step==10) current = original + " #child{font-size:20px}";
            if (step==11) current = base;
            if (step==12) current = original;
            for (const auto doc : {live,full}) {
                const auto n=weva_document_query(doc,"#n");
                switch (step) {
                    case 0: weva_element_set_value(doc,n,"6"); break;
                    case 1: weva_element_set_value(doc,n,"11"); break;
                    case 2: weva_element_set_value(doc,n,"12"); break;
                    case 3: weva_element_set_value(doc,n,"5"); break;
                    case 4: weva_element_set_attribute(doc,n,"min","6"); break;
                    case 5: weva_element_set_attribute(doc,n,"min","1"); break;
                    case 6: weva_element_set_value(doc,n,"11"); weva_element_set_attribute(doc,n,"disabled",""); break;
                    case 7: weva_element_set_attribute(doc,n,"disabled",nullptr); break;
                    case 8: weva_element_set_value(doc,n,"5"); weva_element_set_value(doc,n,"12"); break;
                    case 9: weva_element_set_attribute(doc,weva_document_query(doc,"#f"),"class","custom"); break;
                    case 10: case 11: case 12:
                        CHECK(weva_document_set_css(doc,current.data(),current.size()) == WEVA_OK); break;
                    case 13: weva_element_set_value(doc,n,"5"); weva_element_remove(doc,n); break;
                    case 14: CHECK(weva_document_load_html(doc,html,std::strlen(html)) == WEVA_OK); break;
                }
            }
            // Clear the reference's match cache and force a complete layout/
            // paint rebuild while preserving exactly the same live form state.
            CHECK(weva_document_set_css(full,current.data(),current.size()) == WEVA_OK);
            weva_document_set_viewport(full,401,300); weva_document_set_viewport(full,400,300);
            CHECK(weva_document_update(live,0) == WEVA_OK);
            CHECK(weva_document_update(full,0) == WEVA_OK);
            const auto a=capture(live), b=capture(full);
            if (a != b) std::printf("  has range scope %s / %d: %s\n",dependency,step,a.diff(b).c_str());
            CHECK(a == b);
        }
        weva_document_destroy(live); weva_document_destroy(full);
    }
}

void test_abi_incremental_multicol_sizing() {
    std::string html = "<div id=m>";
    for (int i=0;i<12;++i) html += i == 4 ? "<div id=heading class=item></div>" : "<div class=item></div>";
    html += "</div><div id=after>After columns</div>";
    const std::string css = "#m{width:632px;column-count:4;column-width:200px;background:#123}"
        ".item{height:20px;background:#456;break-inside:avoid}#after{background:#789}";
    auto cfg = config(); cfg.viewport_width = 1280; cfg.viewport_height = 720;
    const auto live = weva_document_create(&cfg), full = weva_document_create(&cfg);
    for (const auto doc : {live,full}) {
        CHECK(weva_document_load_html(doc,html.data(),html.size()) == WEVA_OK);
        CHECK(weva_document_set_css(doc,css.data(),css.size()) == WEVA_OK);
        CHECK(weva_document_update(doc,0) == WEVA_OK);
    }
    for (const char* style : {"width:1000px", "width:632px", "font-size:24px", "font-size:16px",
            "column-count:2", "column-count:4", "column-width:100px", "column-width:200px",
            "column-gap:0", "direction:rtl", "direction:ltr",
            "direction:rtl;column-gap:0", "direction:rtl;column-count:5;column-gap:0",
            static_cast<const char*>(nullptr),
            "width:8px;column-width:0;column-count:auto;column-gap:0", static_cast<const char*>(nullptr)}) {
        for (const auto doc : {live,full})
            CHECK(weva_element_set_attribute(doc,weva_document_query(doc,"#m"),"style",style) == WEVA_OK);
        CHECK(weva_document_set_css(full,css.data(),css.size()) == WEVA_OK);
        weva_document_set_viewport(full,1281,720); weva_document_set_viewport(full,1280,720);
        CHECK(weva_document_update(live,0) == WEVA_OK);
        CHECK(weva_document_update(full,0) == WEVA_OK);
        const auto a=capture(live), b=capture(full);
        if (a != b) std::printf("multicol sizing %s: %s\n",style ? style : "restore",a.diff(b).c_str());
        CHECK(a == b);
    }
    for (const char* style : {"column-span:all", "column-span:all;height:40px;margin:10px 0",
            "column-span:none", "column-span:all;height:0;margin:-5px 0", "display:none",
            "column-span:all;direction:rtl", static_cast<const char*>(nullptr)}) {
        for (const auto doc : {live, full})
            CHECK(weva_element_set_attribute(doc, weva_document_query(doc,"#heading"), "style", style) == WEVA_OK);
        CHECK(weva_document_set_css(full, css.data(), css.size()) == WEVA_OK);
        weva_document_set_viewport(full,1281,720); weva_document_set_viewport(full,1280,720);
        CHECK(weva_document_update(live,0) == WEVA_OK);
        CHECK(weva_document_update(full,0) == WEVA_OK);
        CHECK(capture(live) == capture(full));
    }
    weva_document_destroy(live); weva_document_destroy(full);
}

void test_abi_incremental_block_margins() {
    const std::string html = "<div id=p><div id=c></div></div><div id=after>After panel</div>";
    struct Step { const char* target; const char* style; };
    const Step steps[] = {{"#c","margin-left:0;margin-right:auto"},
        {"#c","margin-left:auto;margin-right:auto"},{"#p","direction:rtl"},
        {"#c","margin-left:auto;margin-right:11px"},{"#c","width:400px"},
        {"#p","width:80px;direction:rtl"},
        {"#c","width:auto;max-width:50px;margin-left:auto;margin-right:auto"},
        {"#p","direction:ltr"},{"#c",nullptr},{"#p",nullptr}};
    for (const char* context : {"", "#c{display:flow-root}", "#p{columns:2;column-gap:0}"}) {
        const std::string css = std::string("#p{width:300px;background:#123}#c{width:100px;"
            "height:20px;break-inside:avoid;margin-left:auto;margin-right:11px;background:#456}"
            "#after{background:#789}") + context;
        auto cfg=config();cfg.viewport_width=1280;cfg.viewport_height=720;
        const auto live=weva_document_create(&cfg), full=weva_document_create(&cfg);
        for (const auto doc : {live,full}) {
            CHECK(weva_document_load_html(doc,html.data(),html.size()) == WEVA_OK);
            CHECK(weva_document_set_css(doc,css.data(),css.size()) == WEVA_OK);
            CHECK(weva_document_update(doc,0) == WEVA_OK);
        }
        for (const auto& step : steps) {
            for (const auto doc : {live,full})
                CHECK(weva_element_set_attribute(doc,weva_document_query(doc,step.target),"style",step.style) == WEVA_OK);
            CHECK(weva_document_set_css(full,css.data(),css.size()) == WEVA_OK);
            weva_document_set_viewport(full,1281,720);weva_document_set_viewport(full,1280,720);
            CHECK(weva_document_update(live,0) == WEVA_OK);CHECK(weva_document_update(full,0) == WEVA_OK);
            const auto a=capture(live),b=capture(full);
            if (a != b) std::printf("block margin %s %s: %s\n",context,step.style ? step.style : "restore",a.diff(b).c_str());
            CHECK(a == b);
        }
        weva_document_destroy(live);weva_document_destroy(full);
    }
}

void test_abi_deferred_paint_geometry() {
    CHECK(weva_document_update_geometry(nullptr) == WEVA_ERR_INVALID_ARGUMENT);
    for (bool publish : {false, true}) {
        auto c = config();
        auto d = weva_document_create(&c);
        weva_document_add_css(d,kCss,std::strlen(kCss));
        weva_document_load_html(d,kHtml,std::strlen(kHtml));
        const auto serial = weva_document_draw_serial(d);
        CHECK(weva_document_update_geometry(d) == WEVA_OK);
        CHECK(weva_document_draw_serial(d) == serial);
        CHECK(capture(d).draws.empty());
        double x,y,w,h;
        CHECK(weva_element_bounds(d,weva_document_query(d,"#a"),&x,&y,&w,&h) == WEVA_OK);
        CHECK(w > 0 && h > 0);
        CHECK(weva_document_update_geometry(d) == WEVA_OK);
        if (publish) {
            CHECK(weva_document_update(d,0) == WEVA_OK);
            CHECK(capture(d) == build(kHtml,kCss,[](weva_document_t) {}));
            CHECK(weva_document_draw_serial(d) == serial + 1);
        }
        // Also exercises destruction with geometry but no published frame.
        weva_document_destroy(d);
    }
    for (const auto& change : std::vector<std::pair<const char*, const char*>>{
        {"background", "#f80"}, {"color", "#9cf"}, {"opacity", ".4"},
        {"transform", "translate(9px, 7px)"}, {"border-radius", "15px"},
        {"box-shadow", "0 2px 5px #000"}, {"padding", "15px"},
        {"font-size", "19px"}, {"display", "none"}, {"position", "relative"}}) {
        auto c = config();
        auto d = weva_document_create(&c);
        weva_document_add_css(d,kCss,std::strlen(kCss));
        weva_document_load_html(d,kHtml,std::strlen(kHtml));
        weva_document_update(d,0);
        const Frame old = capture(d);
        const auto serial = weva_document_draw_serial(d);
        const auto a = weva_document_query(d,"#a");
        weva_element_set_style(d,a,"width","177px");
        CHECK(weva_document_update_geometry(d) == WEVA_OK);
        CHECK(weva_document_draw_serial(d) == serial);
        CHECK(capture(d) == old);
        double x,y,w,h;
        CHECK(weva_element_bounds(d,a,&x,&y,&w,&h) == WEVA_OK);
        CHECK(w == 197);
        weva_element_set_style(d,a,change.first,change.second);
        CHECK(weva_document_update_geometry(d) == WEVA_OK);
        CHECK(weva_document_update_geometry(d) == WEVA_OK);
        CHECK(weva_document_draw_serial(d) == serial);
        CHECK(capture(d) == old);
        weva_document_update(d,0);
        CHECK(weva_document_draw_serial(d) == serial + 1);
        const Frame expected = build(kHtml,kCss,[&](weva_document_t fresh) {
            auto target = weva_document_query(fresh,"#a");
            weva_element_set_style(fresh,target,"width","177px");
            weva_element_set_style(fresh,target,change.first,change.second);
        });
        const Frame actual = capture(d);
        if (!(actual == expected)) std::fprintf(stderr,"deferred %s: %s\n",change.first,actual.diff(expected).c_str());
        CHECK(actual == expected);
        weva_document_update(d,0);
        CHECK(weva_document_draw_serial(d) == serial + 1);
        weva_document_destroy(d);
    }
}

void test_abi_incremental_collapsed_table_borders() {
    const std::string html = "<div id=container><table id=t><tbody id=g>"
        "<tr id=r1><td id=a><div id=overlay></div></td><td id=b><div></div></td></tr>"
        "<tr id=r2><td id=c><div></div></td><td id=d><div></div></td></tr>"
        "</tbody></table></div><div id=after>Following panel</div>";
    const std::string css = "#container{width:300px}#t{width:200px;border-collapse:collapse;table-layout:fixed}"
        "td{padding:0;border:4px solid red}td>div{height:20px}#after{height:20px;background:blue}"
        "#overlay{position:relative;width:160px;background:blue}";
    struct Step { const char* target; const char* attribute; const char* value; };
    const Step steps[] = {
        {"#t","style","position:relative"},
        {"#a","style","position:relative;background:cyan"},
        {"#overlay","style","z-index:-1"},
        {"#after","style","background:green"},
        {"#a","style","position:relative;z-index:0;background:cyan"},
        {"#after","style","background:purple"},
        {"#a","style","position:relative;z-index:-1;background:cyan"},
        {"#overlay","style","z-index:3"},
        {"#after","style","background:green"},
        {"#a","style","position:relative;background:cyan"},
        {"#overlay","style","z-index:-1"},
        {"#a","style",nullptr},{"#overlay","style",nullptr},{"#t","style",nullptr},

        {"#after","style","background:green"},{"#after","style",nullptr},
        {"#overlay","style","position:static"},{"#overlay","style",nullptr},
        {"#a","style","position:relative;background:cyan"},
        {"#overlay","style","position:static"},{"#after","style","background:green"},
        {"#overlay","style","position:absolute;left:10px;top:4px"},
        {"#container","style","transform:translate(8px,4px);overflow:hidden;width:120px"},
        {"#overlay","style","background:purple;z-index:3"},
        {"#container","style",nullptr},{"#overlay","style",nullptr},{"#a","style",nullptr},
        {"#overlay","style","position:absolute;left:80px;top:0"},
        {"#container","style","overflow:hidden;width:100px"},
        {"#after","style","background:purple"},
        {"#container","style","overflow:hidden;width:100px;position:relative"},
        {"#after","style","background:green"},
        {"#container","style","overflow:hidden;width:100px;position:relative;border-radius:20px"},
        {"#overlay","style","position:fixed;left:80px;top:0"},
        {"#container","style","overflow:hidden;width:100px;transform:translate(0,0);border-radius:20px"},
        {"#after","style","background:purple"},
        {"#container","style","overflow:hidden;width:100px"},
        {"#after","style","background:green"},
        {"#container","style",nullptr},{"#overlay","style",nullptr},
        {"#a","style","border-color:blue"},{"#a","style","border-color:rgba(0,0,255,.5)"},
        {"#b","style","border-left:8px solid green"},{"#b","style","border-left:2px solid green"},
        {"#a","style","border-right:hidden"},{"#a","style",nullptr},{"#b","style",nullptr},
        {"#r1","style","border:10px solid purple"},{"#r1","style",nullptr},
        {"#g","style","border:6px solid orange"},{"#g","style",nullptr},
        {"#t","style","border:8px solid green;padding:20px"},{"#t","style",nullptr},
        {"#t","style","border-collapse:separate;border-spacing:3px"},{"#t","style",nullptr},
        {"#a","rowspan","2"},{"#a","rowspan",nullptr},
        {"#a","colspan","2"},{"#a","colspan",nullptr},
        {"#r2","style","display:none"},{"#r2","style",nullptr},
        {"#container","style","transform:translate(8px,4px);overflow:hidden;width:120px"},
        {"#container","style",nullptr},
        {"#t","style","direction:rtl"},{"#t","style",nullptr}
    };
    auto cfg = config();
    const auto live = weva_document_create(&cfg), full = weva_document_create(&cfg);
    for (const auto doc : {live,full}) {
        CHECK(weva_document_load_html(doc,html.data(),html.size()) == WEVA_OK);
        CHECK(weva_document_set_css(doc,css.data(),css.size()) == WEVA_OK);
        CHECK(weva_document_update(doc,0) == WEVA_OK);
    }
    int step_index = -1;
    const auto compare = [&]() {
        ++step_index;
        CHECK(weva_document_set_css(full,css.data(),css.size()) == WEVA_OK);
        weva_document_set_viewport(full,401,300);weva_document_set_viewport(full,400,300);
        CHECK(weva_document_update(live,0) == WEVA_OK);
        CHECK(weva_document_update(full,0) == WEVA_OK);
        const auto a=capture(live),b=capture(full);
        if (a != b) std::printf("collapsed table incremental step %d: %s\n",step_index,a.diff(b).c_str());
        CHECK(a == b);
    };
    for (const auto& step : steps) {
        for (const auto doc : {live,full})
            CHECK(weva_element_set_attribute(doc,weva_document_query(doc,step.target),step.attribute,step.value) == WEVA_OK);
        compare();
    }
    for (const char* position : {"position:absolute;left:80px;top:0", "position:fixed;left:80px;top:0"}) {
        for (const auto doc : {live,full})
            CHECK(weva_element_set_attribute(doc,weva_document_query(doc,"#overlay"),"style",position) == WEVA_OK);
        for (const char* owner : {"overflow:hidden;width:100px;border-radius:20px",
                "overflow:hidden;width:100px;position:relative;border-radius:20px",
                "overflow:hidden;width:100px;transform:translate(0,0);border-radius:20px"}) {
            for (const auto doc : {live,full}) {
                CHECK(weva_element_set_attribute(doc,weva_document_query(doc,"#container"),"style",owner) == WEVA_OK);
                CHECK(weva_document_update(doc,0) == WEVA_OK);
            }
            for (double offset : {20.0,0.0}) {
                for (const auto doc : {live,full})
                    CHECK(weva_element_set_scroll(doc,weva_document_query(doc,"#container"),offset,0) == WEVA_OK);
                compare();
            }
        }
    }
    for (const auto doc : {live,full}) CHECK(weva_element_remove(doc,weva_document_query(doc,"#r2")) == WEVA_OK);
    compare();
    IncrementalBindingData data;
    data.values = {{"Rows","1"},{"Cols","1"},{"Tracks","1"}};
    weva_binding_source source{&data,&IncrementalBindingData::read,&IncrementalBindingData::count};
    const std::string bound_html = "<table id=t><colgroup><col style='width:40px' span='{{ Tracks }}'></colgroup>"
        "<tbody><tr><td rowspan='{{ Rows }}' colspan='{{ Cols }}'><div></div></td><td><div></div></td></tr>"
        "<tr><td><div></div></td><td><div></div></td></tr></tbody></table>";
    for (const auto doc : {live,full}) {
        CHECK(weva_document_load_html(doc,bound_html.data(),bound_html.size()) == WEVA_OK);
        weva_document_set_binding_source(doc,&source);
        weva_document_refresh_bindings(doc);
        CHECK(weva_document_update(doc,0) == WEVA_OK);
    }
    for (const char* path : {"Rows","Cols","Tracks"}) for (const char* value : {"2","1"}) {
        data.values[path] = value;
        for (const auto doc : {live,full}) CHECK(weva_document_refresh_bindings(doc) > 0);
        compare();
    }
    weva_document_destroy(live);weva_document_destroy(full);
}

void test_abi_hidden_subtree_restyle() {
    // A binding that keeps a closed panel current writes styles and attributes
    // into a `display: none` subtree. Nothing there has a box before or after,
    // so the frame is unchanged -- and publishing a new one rebuilt, laid out
    // and repainted the whole page for nothing. The writes must still land:
    // opening the panel shows exactly what a document born that way shows.
    const char* html =
        "<div id=hud class=card>HUD</div>"
        "<div id=panel class=gone><div id=row><span id=hp>100</span><i id=bar></i></div></div>";
    const char* css =
        ".card { background: #234; padding: 8px }"
        ".gone { display: none }"
        "#bar { display: block; height: 4px; background: #c33 }";
    const auto mutate = [](weva_document_t d) {
        weva_element_set_style(d, weva_document_query(d, "#bar"), "width", "37px");
        weva_element_set_attribute(d, weva_document_query(d, "#row"), "style", "padding-left: 9px");
        weva_element_set_attribute(d, weva_document_query(d, "#hp"), "class", "low");
    };
    auto c = config();
    auto d = weva_document_create(&c);
    weva_document_add_css(d, css, std::strlen(css));
    weva_document_load_html(d, html, std::strlen(html));
    weva_document_update(d, 0);
    const Frame before = capture(d);
    const auto serial = weva_document_draw_serial(d);
    for (int i = 0; i < 3; ++i) {
        mutate(d);
        CHECK(weva_document_update(d, 0) == WEVA_OK);
        CHECK(weva_document_draw_serial(d) == serial);
    }
    CHECK(capture(d) == before);

    // Opening it is the panel's own display change, which rebuilds as usual.
    weva_element_set_attribute(d, weva_document_query(d, "#panel"), "class", "");
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    CHECK(weva_document_draw_serial(d) == serial + 1);
    const Frame expected = build(html, css, [&](weva_document_t fresh) {
        mutate(fresh);
        weva_element_set_attribute(fresh, weva_document_query(fresh, "#panel"), "class", "");
    });
    const Frame opened = capture(d);
    if (opened != expected) std::printf("hidden subtree: %s\n", opened.diff(expected).c_str());
    CHECK(opened == expected);
    CHECK(opened != before);

    // A visible element's restyle still publishes.
    weva_element_set_style(d, weva_document_query(d, "#hud"), "padding", "12px");
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    CHECK(weva_document_draw_serial(d) == serial + 2);
    weva_document_destroy(d);
}

void test_abi_incremental_selector_dependencies() {
    // Repeating a host's complete attribute state must not overflow the
    // scoped-mutation budget or restyle unrelated controls. Presence remains
    // distinct from an empty value, and a queued real mutation stays queued.
    {
        auto c = config();
        auto d = weva_document_create(&c);
        const char* html = "<div id=a class=slot></div><div id=b></div>";
        const char* css = "div{height:20px;width:30px;background:red}"
            "[data-state]{width:70px}.selected{background:blue}";
        CHECK(weva_document_load_html(d, html, std::strlen(html)) == WEVA_OK);
        CHECK(weva_document_set_css(d, css, std::strlen(css)) == WEVA_OK);
        CHECK(weva_document_update(d, 0) == WEVA_OK);
        const auto a = weva_document_query(d, "#a");
        const auto b = weva_document_query(d, "#b");
        const auto initial = capture(d);
        const auto serial = weva_document_draw_serial(d);
        weva_stats before{}, after{};
        weva_document_stats(d, &before);
        for (int i = 0; i < 80; ++i) {
            CHECK(weva_element_set_attribute(d, a, "CLASS", "slot") == WEVA_OK);
            CHECK(weva_element_set_attribute(d, b, "disabled", nullptr) == WEVA_OK);
        }
        CHECK(weva_document_update(d, 0) == WEVA_OK);
        weva_document_stats(d, &after);
        CHECK(after.cascade_elements == before.cascade_elements);
        CHECK(weva_document_draw_serial(d) == serial);
        CHECK(capture(d) == initial);
        for (const char* value : {"", static_cast<const char*>(nullptr)}) {
            CHECK(weva_element_set_attribute(d, a, "data-state", value) == WEVA_OK);
            CHECK(weva_element_set_attribute(d, b, "class", "selected") == WEVA_OK);
            for (int i = 0; i < 80; ++i)
                CHECK(weva_element_set_attribute(d, a, "class", "slot") == WEVA_OK);
            CHECK(weva_document_update(d, 0) == WEVA_OK);
            const auto actual = capture(d);
            CHECK(weva_document_set_css(d, css, std::strlen(css)) == WEVA_OK);
            CHECK(weva_document_update(d, 0) == WEVA_OK);
            CHECK(capture(d) == actual);
            double x, y, w, h;
            CHECK(weva_element_bounds(d, a, &x, &y, &w, &h) == WEVA_OK);
            CHECK(w == (value ? 70 : 30));
        }
        weva_document_destroy(d);
    }
    // A footer sibling rule must not broaden unrelated text invalidation.
    // Relevant siblings (including their inherited descendants), filtered
    // ranks and nested selectors must still agree with a full cascade.
    {
        const char* html = "<main><div id=a>one</div><div id=b><span id=child>two</span></div>"
            "<div id=c></div></main><footer><kbd>A</kbd><kbd>B</kbd></footer>";
        const char* rules[] = {
            "footer kbd + kbd{margin-left:18px}",
            "#a:empty + #b{color:red}",
            "#a:empty ~ #b #child{color:red}",
            "#b:is(#a:empty + #b){color:red}",
            "div:nth-last-child(1 of :empty){height:40px}",
            "@scope (#a:empty + #b){span{color:red}}",
            "#a.selected + #b{color:red}",
        };
        for (const char* rule : rules) {
            auto c = config();
            auto d = weva_document_create(&c);
            const std::string css = std::string("div{height:20px}span{color:inherit}") + rule;
            CHECK(weva_document_load_html(d, html, std::strlen(html)) == WEVA_OK);
            CHECK(weva_document_set_css(d, css.data(), css.size()) == WEVA_OK);
            CHECK(weva_document_update(d, 0) == WEVA_OK);
            const auto a = weva_document_query(d, "#a");
            for (const char* value : {"", "three"}) {
                weva_stats before{}, after{};
                weva_document_stats(d, &before);
                CHECK(weva_element_set_text(d, a, value) == WEVA_OK);
                CHECK(weva_document_update(d, 0) == WEVA_OK);
                weva_document_stats(d, &after);
                if (rule == rules[0]) CHECK(after.cascade_elements - before.cascade_elements == 1);
                const auto actual = capture(d);
                CHECK(weva_document_set_css(d, css.data(), css.size()) == WEVA_OK);
                CHECK(weva_document_update(d, 0) == WEVA_OK);
                CHECK(capture(d) == actual);
            }
            // Two roots must not be folded together when the earlier root's
            // skipped sibling contains a separate real mutation.
            CHECK(weva_element_set_attribute(d, a, "class", "selected") == WEVA_OK);
            CHECK(weva_element_set_text(d, weva_document_query(d, "#child"), "changed") == WEVA_OK);
            CHECK(weva_document_update(d, 0) == WEVA_OK);
            const auto actual = capture(d);
            CHECK(weva_document_set_css(d, css.data(), css.size()) == WEVA_OK);
            CHECK(weva_document_update(d, 0) == WEVA_OK);
            CHECK(capture(d) == actual);
            weva_document_destroy(d);
        }
    }
    // A selector-independent inline write does not change descendant style
    // inputs unless an inherited value changes or a child explicitly inherits
    // a normally non-inherited property. Compare every optimized result with
    // a forced full cascade, including equal-value dependency-source changes.
    {
        std::string html = "<div id=panel><div id=a><div id=grandchild></div></div><div id=b></div>";
        for (int i = 0; i < 100; ++i) html += "<div class=cell></div>";
        html += "</div>";
        const std::string base = "body{margin:0}#panel{width:200px;padding-left:0}"
            "#panel div{height:4px;background:currentColor;color:inherit}#a{height:auto}";
        struct Scenario { const char* css; const char* mutation; bool local; };
        const Scenario scenarios[] = {
            {"", "padding-left:11px", true},
            {"#a{padding-left:inherit}#grandchild{padding-left:inherit}", "padding-left:11px", false},
            {"#a{padding-left:var(--missing,inherit)}", "padding-left:11px", false},
            {"@layer low,high;@layer low{#a{padding-left:inherit}}"
             "@layer high{#a{padding-left:revert-layer}}", "padding-left:11px", false},
            {"#a{padding-left:var(--gap,0px)}", "--gap:11px", false},
            {"", "color:red", false},
            {"#panel[style] #b{padding-left:11px}", "padding-left:11px", false},
            {"#panel::before{content:'x';padding-left:inherit}", "padding-left:11px", true},
            {"", "display:none", false},
        };
        for (const auto& scenario : scenarios) {
            auto c = config();
            auto d = weva_document_create(&c);
            const std::string css = base + scenario.css;
            CHECK(weva_document_set_css(d, css.data(), css.size()) == WEVA_OK);
            CHECK(weva_document_load_html(d, html.data(), html.size()) == WEVA_OK);
            CHECK(weva_document_update(d, 0) == WEVA_OK);
            const auto compare_full = [&] {
                const Frame actual = capture(d);
                CHECK(weva_document_set_css(d, css.data(), css.size()) == WEVA_OK);
                CHECK(weva_document_update(d, 0) == WEVA_OK);
                const Frame expected = capture(d);
                if (actual != expected) std::printf("inline cascade %s / %s: %s\n", scenario.css,
                    scenario.mutation, actual.diff(expected).c_str());
                CHECK(actual == expected);
            };
            weva_stats before{}, after{};
            weva_document_stats(d, &before);
            CHECK(weva_element_set_attribute(d, weva_document_query(d, "#panel"), "style", scenario.mutation) == WEVA_OK);
            CHECK(weva_document_update(d, 0) == WEVA_OK);
            weva_document_stats(d, &after);
            if (scenario.local) CHECK(after.cascade_elements - before.cascade_elements == 1);
            compare_full();
            CHECK(weva_element_set_attribute(d, weva_document_query(d, "#panel"), "style", "padding-left:0") == WEVA_OK);
            CHECK(weva_document_update(d, 0) == WEVA_OK);
            compare_full();
            // Same computed padding, different dependency: the next parent
            // update must see the newly explicit inherit source.
            CHECK(weva_element_set_attribute(d, weva_document_query(d, "#a"), "style", "padding-left:inherit") == WEVA_OK);
            CHECK(weva_document_update(d, 0) == WEVA_OK);
            CHECK(weva_element_set_attribute(d, weva_document_query(d, "#panel"), "style", "padding-left:12px") == WEVA_OK);
            CHECK(weva_document_update(d, 0) == WEVA_OK);
            compare_full();
            // Multiple writes in a batch must not hide a descendant mutation
            // when overlapping selector scopes are folded to their parent.
            CHECK(weva_element_set_attribute(d, weva_document_query(d, "#panel"), "style", "padding-left:13px") == WEVA_OK);
            CHECK(weva_element_set_attribute(d, weva_document_query(d, "#b"), "style", "height:7px;color:blue") == WEVA_OK);
            CHECK(weva_document_update(d, 0) == WEVA_OK);
            compare_full();
            weva_document_destroy(d);
        }
    }
    {
        const char* html = "<div id=panel><div id=child></div></div>";
        const char* css = "body{margin:0}#panel{width:50px;height:50px}#child{width:10px;height:10px;background:red}"
            "#panel:hover #child{background:green}#panel:active #child{background:blue}";
        auto c = config();
        auto d = weva_document_create(&c);
        weva_document_set_css(d, css, std::strlen(css));
        weva_document_load_html(d, html, std::strlen(html));
        weva_document_update(d, 0);
        for (unsigned buttons : {0u, 1u, 0u}) {
            // Outside the child, so only the parent's observable state flips.
            weva_document_set_pointer(d, 30, 30, buttons);
            CHECK(weva_document_update(d, 0) == WEVA_OK);
            const Frame actual = capture(d);
            CHECK(weva_document_set_css(d, css, std::strlen(css)) == WEVA_OK);
            CHECK(weva_document_update(d, 0) == WEVA_OK);
            CHECK(actual == capture(d));
        }
        // Consumed state changes must not disable later local inline writes.
        weva_stats before{}, after{};
        weva_document_stats(d, &before);
        weva_element_set_style(d, weva_document_query(d, "#panel"), "padding-left", "2px");
        weva_document_update(d, 0);
        weva_document_stats(d, &after);
        CHECK(after.cascade_elements - before.cascade_elements == 1);
        weva_document_destroy(d);
    }
    std::string html = "<button id=hovered>Hover</button><section id=other>";
    for (int i = 0; i < 300; ++i) html += "<div class=row><span>Unrelated</span></div>";
    html += "</section><label><input id=switch type=checkbox><i class=light>Light</i></label>"
            "<aside id=launcher></aside><div id=backdrop></div>";
    const std::string base = "body{margin:0}button{display:block;width:100px;height:24px}"
        "button:hover{color:blue}button:active{color:red}.row{height:1px}"
        "input:checked~.light{color:red}body:has(#launcher[open]) #backdrop{color:green}";
    const char* dependent[] = {"", "body:has(#hovered:hover) #other{color:red}",
        "#hovered:hover~#other{color:red}", "#hovered[style]~#other{color:red}",
        "body:has(#hovered[style]) #other{color:red}",
        ":is(body:has(:is(#hovered:hover))) #other{color:red}",
        "body:has(#hovered:active) #other{color:red}", "#hovered:active~#other{color:red}"};
    for (size_t scenario = 0; scenario < sizeof(dependent) / sizeof(*dependent); ++scenario) {
        const std::string css = base + dependent[scenario];
        auto c = config();
        auto d = weva_document_create(&c);
        weva_document_set_css(d, css.data(), css.size());
        weva_document_load_html(d, html.data(), html.size());
        weva_document_update(d, 0);
        const auto check_full = [&] {
            const Frame incremental = capture(d);
            // Recompile the same sheets: all styles/boxes are recomputed,
            // retaining the input state and identical font atlas history.
            CHECK(weva_document_set_css(d, css.data(), css.size()) == WEVA_OK);
            CHECK(weva_document_update(d, 0) == WEVA_OK);
            const Frame full = capture(d);
            if (incremental != full) std::printf("selector dependency %zu: %s\n", scenario, incremental.diff(full).c_str());
            CHECK(incremental == full);
        };
        weva_stats before{}, after{};
        weva_document_stats(d, &before);
        weva_document_set_pointer(d, 5, 5, 0);
        weva_document_update(d, 0);
        weva_document_stats(d, &after);
        if (scenario == 0) CHECK(after.cascade_elements - before.cascade_elements <= 2);
        check_full();
        if (scenario == 0) {
            weva_stats full{};
            weva_document_stats(d, &full);
            std::printf("relational stylesheet: hover restyled %llu elements; equivalent full cascade %llu\n",
                static_cast<unsigned long long>(after.cascade_elements - before.cascade_elements),
                static_cast<unsigned long long>(full.cascade_elements - after.cascade_elements));
        }
        weva_document_stats(d, &before);
        weva_element_set_style(d, weva_document_query(d, "#hovered"), "padding-left", "2px");
        weva_document_update(d, 0);
        weva_document_stats(d, &after);
        if (scenario == 0) CHECK(after.cascade_elements - before.cascade_elements <= 2);
        check_full();
        weva_document_set_pointer(d, 5, 5, 1);
        weva_document_update(d, 0);
        check_full();
        weva_document_set_pointer(d, 399, 299, 0);
        weva_document_update(d, 0);
        check_full();
        weva_element_set_attribute(d, weva_document_query(d, "#switch"), "checked", "");
        weva_element_set_attribute(d, weva_document_query(d, "#launcher"), "open", "");
        weva_document_update(d, 0);
        check_full();
        weva_document_destroy(d);
    }
}

void test_abi_incremental_positioned_subtree() {
    // A relatively positioned card holding an absolutely positioned badge is
    // the everyday shape of a HUD slot. Incremental layout used to treat any
    // positioned box as nonlocal, so an edit inside one rebuilt, re-laid and
    // repainted the whole page. The replacement now re-applies the relative
    // offsets and places absolute boxes whose containing block it holds; one
    // placed against a block outside it still takes the full path.
    const char* html =
        "<header id=top>unchanged header text</header>"
        "<div id=bar><div class=slot id=s1><i class=icon>A</i><span class=key>1</span></div>"
        "<div class=slot id=s2><i class=icon>B</i><span class=key>2</span></div>"
        "<div class=slot id=s3 style='top:2px'><i class=icon id=leaf>C</i>"
        "<span class=key>3</span><b class=nested><em class=deep>x</em></b></div></div>"
        "<div id=outer><div id=inner><span id=escaped>out</span></div></div>"
        // The rest of the page. A replacement may cover at most half of it,
        // and a slot's content edit is promoted to the whole bar.
        "<ul id=log><li>one</li><li>two</li><li>three</li><li>four</li><li>five</li>"
        "<li>six</li><li>seven</li><li>eight</li><li>nine</li><li>ten</li><li>eleven</li>"
        "<li>twelve</li><li>thirteen</li><li>fourteen</li><li>fifteen</li><li>sixteen</li></ul>";
    const char* css =
        "body{margin:0;font-size:14px}#top{height:30px;background:#123}li{padding:1px}"
        "#bar{display:flex;gap:6px;padding:4px;background:#222}"
        ".slot{position:relative;left:1px;width:48px;height:48px;display:grid;place-items:center;"
        "      background:#345;border:1px solid #567}"
        ".key{position:absolute;top:2px;left:3px;font-size:9px;color:#ccc}"
        ".nested{position:relative;top:-3px}.deep{position:absolute;right:0;bottom:0}"
        "#outer{position:relative;height:40px}#inner{padding:3px}"
        "#escaped{position:absolute;right:4px;top:0}";
    struct Case { const char* target; const char* style; bool retains_header; };
    const Case cases[] = {
        {"#leaf", "padding-left:5px", true},        // inside a slot: local
        {"#leaf", "padding-left:7px", true},
        {".deep", "right:6px", true},               // absolute, placed inside the slot
        {"#s3 .nested", "top:-5px", true},          // nested relative offset changes
        {"#s3", "top:5px", true},                   // the replaced root's own offset
        {"#inner", "padding:6px", true},            // escaped box: its container is replaced
    };
    auto c = config(400, 300);
    auto live = weva_document_create(&c);
    weva_document_add_css(live, css, std::strlen(css));
    weva_document_load_html(live, html, std::strlen(html));
    weva_document_update(live, 0);
    std::vector<std::pair<const char*, const char*>> applied;
    for (const Case& k : cases) {
        size_t n = 0;
        const uint64_t* before = weva_document_draw_versions(live, &n);
        const uint64_t header_version = n ? before[1] : 0;   // [0] is the page, [1] the header
        CHECK(weva_element_set_attribute(live, weva_document_query(live, k.target), "style", k.style) ==
              WEVA_OK);
        applied.emplace_back(k.target, k.style);
        CHECK(weva_document_update(live, 0) == WEVA_OK);
        const Frame expected = build(html, css, [&](weva_document_t fresh) {
            for (const auto& a : applied)
                weva_element_set_attribute(fresh, weva_document_query(fresh, a.first), "style", a.second);
        });
        // build() uses the default 400x300 viewport too.
        const Frame actual = capture(live);
        if (actual != expected)
            std::printf("positioned subtree %s {%s}: %s\n", k.target, k.style, actual.diff(expected).c_str());
        CHECK(actual == expected);
        const uint64_t* after = weva_document_draw_versions(live, &n);
        if (k.retains_header) CHECK(n > 1 && after[1] == header_version);
        else CHECK(n > 1 && after[1] != header_version);
    }
    weva_document_destroy(live);
}

namespace {
// Without an attribute the value is the element's new text.
struct RetainedStep { const char* target; const char* attribute; const char* value; };
weva_status apply_step(weva_document_t d, const RetainedStep& step) {
    const weva_element_t target = weva_document_query(d, step.target);
    return step.attribute ? weva_element_set_attribute(d, target, step.attribute, step.value)
                          : weva_element_set_text(d, target, step.value);
}
// After every step the live document must equal a fresh one given the same
// state up front: the draws and the bounds of every element.
void check_steps_match_fresh(const char* name, const char* html, const char* css,
                             const std::vector<RetainedStep>& steps) {
    const auto c = config();
    const auto live = weva_document_create(&c);
    weva_document_add_css(live, css, std::strlen(css));
    weva_document_load_html(live, html, std::strlen(html));
    CHECK(weva_document_update(live, 0) == WEVA_OK);
    for (size_t n = 0; n < steps.size(); ++n) {
        CHECK(apply_step(live, steps[n]) == WEVA_OK);
        CHECK(weva_document_update(live, 0) == WEVA_OK);
        const Frame expected = build(html, css, [&](weva_document_t fresh) {
            for (size_t i = 0; i <= n; ++i) apply_step(fresh, steps[i]);
        });
        const Frame actual = capture(live);
        if (actual != expected)
            std::printf("%s step %zu: %s\n", name, n, actual.diff(expected).c_str());
        CHECK(actual == expected);
    }
    weva_document_destroy(live);
}
} // namespace

// An item that a short line shrank keeps the width its style asks for as its
// contribution. The size the line settled on hid the growth of a neighbour, so
// the pill around them kept the old width.
void test_abi_incremental_shrunk_item_contribution() {
    check_steps_match_fresh("shrunk item",
        "<div id=bar><div id=centre><div id=pill><span id=a></span><span id=b></span>"
        "<span id=c></span></div><p>line below</p></div></div><section>rest of the page</section>"
        "<section>rest of the page</section><section>rest of the page</section>",
        "body{margin:0}#bar{display:flex;justify-content:space-between;background:#123}"
        "#centre{display:flex;flex-direction:column;align-items:center}"
        "#pill{display:flex;gap:8px;padding:6px 14px;border:1px solid #fff;background:#345}"
        "#pill span{width:40px;height:10px;background:#fff}p{margin:0;font-size:6px}",
        {{"#a", "style", "padding-left:11px"}, {"#a", "style", "width:67px"},
         {"#a", "style", "padding-left:3px"}, {"#b", "style", "width:90px;padding-right:9px"},
         {"#b", "style", ""}, {"#c", "style", "min-width:55px"}, {"#c", "style", "max-width:12px"},
         {"#c", "style", "flex-grow:1"}, {"#a", "style", ""}});
}

// A percentage height with no definite parent follows its content, so a small
// update inside it moves the page. The update measured it against the height
// its parent happened to have and kept that. Where the parent is definite the
// box keeps its height and what is inside it is placed against that.
void test_abi_incremental_percentage_height() {
    // One letter throughout: the glyph texture must not depend on the order
    // in which texts appeared.
    const std::string rest = "<section>aaaa</section><section>aaaa</section><section>aaaa</section>"
                             "<section>aaaa</section><section>aaaa</section>";
    const char* longer = "aaaaa aaaa aaaa aaaaa aa aaaa aaaaa aa a aaaaaa aaa aaaa";
    const auto run = [&](const char* name, const std::string& html, const char* css) {
        check_steps_match_fresh(name, (html + rest).c_str(), css,
            {{"#t", nullptr, longer}, {"#t", nullptr, "aa"}, {"#t", "style", "padding:7px"},
             {"#t", nullptr, longer}, {"#t", "style", "height:50%"}, {"#t", nullptr, "aa"}});
    };
    const char* const box = "p{margin:0}#w{width:200px}#h{height:100%;background:#123}";
    run("auto parent", "<div id=w><div id=h><p id=t>aa</p></div></div>", box);
    run("definite parent", "<div id=w style='height:90px'><div id=h><p id=t>aa</p></div></div>", box);
    run("minimum", "<div id=w><div id=h style='height:auto;min-height:60%'><p id=t>aa</p></div></div>", box);
    run("item stretched to its own height", "<div style='display:flex'><div id=w><div id=h>"
        "<p id=t>aa</p></div><b>aaa</b></div></div>", box);
    run("item stretched to its neighbour", "<div style='display:flex'><div id=w><div id=h>"
        "<p id=t>aa</p></div></div><div style='width:9px;height:140px'></div></div>", box);
    run("column item", "<div style='display:flex;flex-direction:column;height:300px'><div id=w><div id=h>"
        "<p id=t>aa</p></div><b>aaa</b></div></div>", box);
    run("grid item", "<div style='display:grid;height:300px;grid-template-rows:80px 1fr'><div id=w><div id=h>"
        "<p id=t>aa</p></div></div><div id=n style='height:50%'>aa</div></div>", box);
    run("percentage of the whole page", "<div id=w style='height:100%'><div id=h><p id=t>aa</p></div></div>",
        "html{min-height:50%}p{margin:0}#w{width:200px}#h{height:100%;background:#123}");
}

// Containers nested so deep that a pass lays the same one out many times and
// reuses what it got the last time at that size.
void test_abi_incremental_nested_containers() {
    for (const char* css : {".r{display:flex;flex:1;padding:1px 0 0 1px}", ".r{display:grid;grid-template-columns:auto 1fr;gap:1px}",
                            ".r{display:flex;flex:1}.r:nth-child(3n){flex-direction:column}.r:nth-child(2n){height:90%}",
                            ".r{overflow:hidden}.r>i{float:left}"}) {
        std::string html = "<main>";
        for (int i = 0; i < 30; ++i) html += "<div class=r id=r" + std::to_string(i) + "><i></i><p id=t" + std::to_string(i) + ">aa a</p>";
        html += "<b>a</b>";
        for (int i = 0; i < 30; ++i) html += "</div>";
        check_steps_match_fresh(css, (html + "</main>").c_str(),
            (std::string("main{width:700px;height:400px}p{margin:0;background:#345}i{display:block;width:4px;height:9px;background:#543}") + css).c_str(),
            {{"#t29", nullptr, "aaaa aa"}, {"#t29", "style", "padding:5px"}, {"#t12", nullptr, "aaaaaa"},
             {"#r20", "style", "padding:3px"}, {"#t3", "style", "height:40px"}, {"#t28", "style", "position:absolute;left:0;height:100%"}});
    }
}

// Out-of-flow boxes whose size comes from their containing block, whose
// contents change, and whose containing block does.
void test_abi_incremental_out_of_flow_sizes() {
    const std::string rest = "<section>aaaa</section><section>aaaa</section><section>aaaa</section>"
                             "<section>aaaa</section><section>aaaa</section><section>aaaa</section>";
    for (const char* box : {"left:0;top:0;width:100%;height:100%", "left:0;top:0;width:50%;max-height:50%;overflow:hidden",
                            "inset:0;max-width:90px;margin:auto", "left:40%;top:5px", "right:10%;min-height:60%",
                            "inset:0;margin:auto;height:50%", "width:30%;height:19.2px;bottom:0"})
        for (const char* display : {"block", "flex;flex-direction:column", "flex;align-items:center", "grid"}) {
            const std::string html = std::string("<div id=w><div id=cb><div id=b style='") + box + ";display:" + display +
                "'><p id=t>aa</p><p style='height:50%'>a</p></div><p id=u>aaa</p></div></div>" + rest;
            check_steps_match_fresh(box, html.c_str(),
                "p{margin:0;background:#345}#w{width:300px;padding:9px}"
                "#cb{position:relative;padding:11px;min-height:80px;background:#567}#b{position:absolute;background:#123}",
                {{"#t", nullptr, "aaaaa aaaa aaaa aaaaa aa aaaa aaaaa aa a aaaaaa aaa aaaa"}, {"#t", "style", "padding:7px"},
                 {"#u", "style", "height:150px"}, {"#t", nullptr, "a"}, {"#w", "style", "width:210px"},
                 {"#t", "style", "height:50%"}, {"#u", "style", ""}});
        }
}

// Percentage edges and maxima inside boxes that are as wide as their contents.
void test_abi_incremental_percentages_in_fitted_boxes() {
    const std::string rest = "<section>aaaa</section><section>aaaa</section><section>aaaa</section>"
                             "<section>aaaa</section><section>aaaa</section><section>aaaa</section>";
    for (const char* container : {"", "display:grid", "display:flex", "display:grid;grid-template-columns:auto 1fr"}) {
        for (const char* item : {"padding:2%", "margin:0 10%", "max-width:60%", "padding:3px 5%;width:30px"}) {
            const std::string html = std::string("<div class=f><div><div style='") + container + "'><div class=o style='" + item +
                "'><div id=t></div></div><i id=u></i></div></div><i></i></div>" + rest;
            check_steps_match_fresh((std::string(container) + " / " + item).c_str(), html.c_str(),
                ".f{display:flex;width:300px}#t{background:#345;height:9px}.o{background:#123}i{display:block;width:7px;height:7px;background:#fff}",
                {{"#t", "style", "padding-left:11px"}, {"#t", "style", "width:67px"}, {"#u", "style", "width:90px"},
                 {"#t", nullptr, "aaaa aaaa"}, {"#t", "style", ""}, {"#t", nullptr, ""}});
        }
    }
}

// Percentages of a size that a row or an area took from its contents.
void test_abi_incremental_percentage_of_content() {
    check_steps_match_fresh("width", "<div class=f><div class=f><div style='width:80%'><div id=t></div></div></div></div>",
        ".f{display:flex}#t{background:#123;height:9px}",
        {{"#t", "style", "padding-left:11px"}, {"#t", "style", "padding-left:19px"}, {"#t", "style", ""}});
    check_steps_match_fresh("height", "<div style='display:grid'><div style='display:flex'><div style='height:100%'>"
        "<div id=t style='height:70px'></div></div></div></div><p>aa</p>", "#t{background:#123}",
        {{"#t", "style", "height:20px"}, {"#t", "style", "height:30px"}, {"#t", "style", ""}});
}

// An inline box between blocks that has nothing to show until it has padding.
void test_abi_incremental_empty_inline_box() {
    check_steps_match_fresh("empty inline box", "<div></div><span id=t></span>", "#t{background:#123}",
        {{"#t", "style", "color:#123"}, {"#t", "style", "padding-left:11px"}, {"#t", "style", "padding-left:9px"}});
}

// An item as wide as its contents, shrunk in its line, in a track that holds it.
void test_abi_incremental_shrunk_max_content_item() {
    check_steps_match_fresh("shrunk max-content item",
        "<div class=row><div style='display:grid;width:120px'><div><p></p><div class=row>aaaa<div class=row style='width:max-content'>"
        "<div style='height:100%'>aaaa aaaa aaaa aa aaaa</div>aaaa<span id=t></span></div></div></div></div></div>"
        "<section>aaaa</section><section>aaaa</section><section>aaaa</section><section>aaaa</section>"
        "<section>aaaa</section><section>aaaa</section><section>aaaa</section><section>aaaa</section>",
        "body{margin:0;font:16px/20px monospace}.row{display:flex}",
        {{"#t", "style", "width:37px"}, {"#t", "style", "padding-left:12px"}, {"#t", "style", "width:90px"}, {"#t", "style", ""}});
}

// Text in a column of its own, inside a box that a flex column fits to it.
void test_abi_incremental_fitted_column_item() {
    const std::string rest = "<section>aaaa</section><section>aaaa</section><section>aaaa</section><section>aaaa</section>"
                             "<section>aaaa</section><section>aaaa</section><section>aaaa</section><section>aaaa</section>";
    for (const char* height : {"", ";height:300px", ";height:40px"}) {
        const std::string html = std::string("<div class=row><div style='flex-direction:column;flex:1") + height + "' class=row>"
            "<p></p><div style='align-self:flex-end'><p></p><div><div style='display:grid;grid-template-columns:30% 1fr'>"
            "<span id=t>aaaa aaaa aaaa aa aaaa</span></div></div></div></div><div style='flex:1'></div></div>" + rest;
        check_steps_match_fresh("fitted column item", html.c_str(),
            "body{margin:0;font:16px/20px monospace}.row{display:flex}",
            {{"#t", "style", "padding-left:11px"}, {"#t", "style", "top:3px;left:2px"}, {"#t", "style", "width:37px"},
             {"#t", "style", "padding-left:12px;top:4px"}, {"#t", "style", ""}, {"#t", nullptr, "aa aa"},
             {"#t", nullptr, "aaaa aaaa aaaa aaaa aaaa aaaa"}});
    }
}

// Vertical text beside something that changes, laid out twice at one size.
void test_abi_incremental_vertical_grid_item() {
    check_steps_match_fresh("vertical grid item",
        "<div id=g><div></div><div></div>aaaa<div id=v>aa aaa aa<i id=t></i></div></div>",
        "#g{display:grid}#v{writing-mode:vertical-rl;width:120px}i{display:block;height:5px}",
        {{"#t", "style", "padding-left:11px"}, {"#t", "style", "padding-left:12px"}, {"#t", nullptr, "a"}});
}

// Contents that decide how far a column item with a height of its own shrinks.
void test_abi_incremental_automatic_minimum() {
    const std::string rest = "<section>aaaa</section><section>aaaa</section><section>aaaa</section>"
                             "<section>aaaa</section><section>aaaa</section><section>aaaa</section>";
    for (const char* item : {"height:80px", "height:80px;max-height:60px", "height:50%", "height:80px;overflow:hidden",
                             "height:60px;flex:0 1 10px"}) {
        const std::string html = std::string("<div id=w><div id=a style='") + item + "'><p id=t style='height:80px'>a</p>"
            "<p style='height:20%'></p></div><div id=b style='" + item + "'><p id=u style='height:30px'>a</p></div></div>" + rest;
        check_steps_match_fresh(item, html.c_str(),
            "p{margin:0;background:#345}#w{display:flex;flex-direction:column;width:200px;height:110px}#a,#b{background:#123}",
            {{"#t", "style", "height:50px"}, {"#u", "style", "height:75px"}, {"#t", "style", "height:10px"},
             {"#t", "style", "height:95px"}, {"#u", nullptr, "aaaa aaaa aaaa aaaa aaaa"}, {"#w", "style", "height:300px"},
             {"#t", "style", "height:60px"}, {"#w", "style", ""}});
    }
}

// Offsets and gaps that are percentages of a height that changes.
void test_abi_incremental_percentage_offsets() {
    const std::string rest = "<section>aaaa</section><section>aaaa</section><section>aaaa</section>"
                             "<section>aaaa</section><section>aaaa</section><section>aaaa</section>";
    const std::string moved = "<b class=r id=r></b><p id=t style='height:20px'>a</p>";
    const std::string beside = "<p id=u style='height:30px'>a</p>";
    const std::pair<const char*, std::string> parents[] = {
        {"fixed", "<div style='height:90px'>" + moved + "</div>" + beside},
        {"auto", "<div>" + moved + "</div>" + beside},
        {"flex row", "<div style='display:flex'><div>" + moved + "</div>" + beside + "</div>"},
        {"flex column", "<div style='display:flex;flex-direction:column;height:90px'><div style='flex:1'>" + moved +
                        "</div>" + beside + "</div>"},
        {"grid", "<div style='display:grid;grid-template-columns:1fr 1fr'><div>" + moved + "</div>" + beside +
                 "<b class=r></b></div>"},
        {"grid items", "<div style='display:grid;row-gap:20%'>" + moved + beside + "</div>"},
        {"insets", "<div style='position:absolute;inset:10px 50px'>" + moved + "</div>" + beside},
        {"text", "<div style='height:90px'>aa <span class=r>aa</span>" + moved + "</div>" + beside},
        {"text in a row", "<div style='display:flex'><div>aa <span class=r>aa</span></div>" + moved + beside + "</div>"},
    };
    for (const auto& parent : parents) {
        const std::string html = "<div id=w>" + parent.second + "</div>" + rest;
        check_steps_match_fresh(parent.first, html.c_str(),
            "p{margin:0;background:#345}#w{width:300px}.r{display:block;position:relative;top:50%;left:10%;"
            "width:20px;height:10px;background:#fff}span.r{display:inline}",
            {{"#t", "style", "height:50px"}, {"#u", "style", "height:75px"}, {"#t", "style", "height:10px"},
             {"#r", "style", "top:25%"}, {"#t", nullptr, "aaaa aaaa"}, {"#r", "style", "bottom:10%;top:auto"},
             {"#u", "style", "height:5px"}, {"#r", "style", "padding-top:7px"}, {"#w", "style", "width:200px"}});
    }
}

// Auto margins around something whose size changes, or whose container's does.
void test_abi_incremental_auto_margins() {
    const std::string rest = "<section>aaaa</section><section>aaaa</section><section>aaaa</section>"
                             "<section>aaaa</section><section>aaaa</section><section>aaaa</section>";
    for (const char* display : {"flex", "flex;flex-direction:column", "flex;flex-wrap:wrap-reverse", "grid",
                                "grid;grid-template-columns:auto auto"})
        for (const char* margin : {"auto", "auto 0", "0 auto", "auto 3px 0 auto"}) {
            const std::string html = std::string("<div id=w style='display:") + display + "'><div id=a style='margin:" +
                margin + "'><p id=t>aa</p></div><div id=b style='margin:" + margin +
                ";width:50px'><p id=u>aa</p></div><p id=v>aaa</p></div>" + rest;
            check_steps_match_fresh(margin, html.c_str(),
                "p{margin:0;background:#345}#w{width:300px;min-height:90px;padding:9px;background:#567}#a,#b{background:#123}",
                {{"#t", nullptr, "aaaaa aaaa aaaa aaaaa aa aaaa"}, {"#u", "style", "padding:7px"}, {"#u", "style", "height:30px"},
                 {"#v", "style", "height:130px"}, {"#t", nullptr, "a"}, {"#w", "style", (std::string("height:200px;display:") + display).c_str()},
                 {"#u", nullptr, "aaa"}, {"#t", "style", "width:70px"}});
        }
}

// An edit behind an ellipsis changes nothing in sight of its own box, but the
// room the text asks for.
void test_abi_incremental_text_behind_an_ellipsis() {
    const std::string rest = "<section>aaaa</section><section>aaaa</section><section>aaaa</section>"
                             "<section>aaaa</section><section>aaaa</section><section>aaaa</section>";
    for (const char* cut : {"white-space:nowrap;text-overflow:ellipsis",
                            "display:-webkit-box;-webkit-box-orient:vertical;-webkit-line-clamp:1"}) {
        const std::string css = std::string(".r{display:flex;width:300px}.r>div{min-width:0}.e{overflow:hidden;") +
            cut + "}";
        check_steps_match_fresh(cut, ("<div class=r><div><div class=e id=a>aaaaaaaa aaaaaaaa aaaaaaaa aaaaaaaa</div></div>"
            "<div><div class=e id=b>aaaaaaaa aaaaaaaa aaaaaaaa aaaaaaaa</div></div></div>" + rest).c_str(), css.c_str(),
            {{"#a", nullptr, "aaaaaaaa aaaaaaaa aaaaaaaa aaaaaaaa aaaaaaaa aaaaaaaa"},
             {"#b", nullptr, "aaaaaaaa aaaaaaaa aaaaaaaa aaaaaaaa aaaaaaaa"}, {"#a", nullptr, "aa"},
             {"#a", nullptr, "aaaaaaaa aaaaaaaa aaaaaaaa"}, {"#b", "style", "padding-left:9px"}});
    }
}

// Badges, tooltips and relative boxes inside text that changes.
void test_abi_incremental_positioned_boxes_in_text() {
    const std::string rest = "<section>aaaa</section><section>aaaa</section><section>aaaa</section>"
                             "<section>aaaa</section><section>aaaa</section><section>aaaa</section>";
    for (const char* badge : {"right:0;top:0;width:9px;height:9px", "left:50%;bottom:100%", "", "display:block",
                              "display:block;width:50%", "position:fixed;right:3px", "position:relative;left:10%"})
        for (const char* link : {"position:relative", "position:relative;top:4px;left:10%", "", "position:relative;padding:3px"}) {
            const std::string html = std::string("<div id=w><p id=p>aa aaa <a id=l style='") + link +
                "'>aaa <b id=t>aa</b><b id=b style='" + badge + "'>a</b> aa</a> a<u id=u>aa</u></p><p>aaa</p></div>" + rest;
            check_steps_match_fresh(badge, html.c_str(),
                "p{margin:0;background:#345}#w{width:150px;padding:9px;position:relative}#b{position:absolute;background:#123}"
                "a{background:#567}",
                {{"#t", nullptr, "aaaaa aaaa aaaa aaaaa aa aaaa aaaaa aa a"}, {"#u", "style", "position:relative;top:3px"},
                 {"#b", nullptr, "aaa aa"}, {"#t", nullptr, "a"}, {"#w", "style", "width:110px"},
                 {"#l", "style", "position:relative;left:6px"}, {"#p", "style", "text-align:center"},
                 {"#b", "style", "position:static"}, {"#b", "style", badge}, {"#t", nullptr, ""}});
        }
}
