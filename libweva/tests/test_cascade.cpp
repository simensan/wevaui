#include "check.h"
#include "weva/cascade.h"
#include "weva/variable_resolver.h"
#include "weva/dom.h"
#include "weva/html.h"
#include "weva/user_agent_stylesheet.h"
#include <memory>
#include <string>
#include <tuple>

using namespace weva;

namespace {

struct Fixture {
    SymbolTable symbols;
    Ref<Document> doc;
    std::vector<std::unique_ptr<Stylesheet>> sheets;
    CascadeEngine engine;
    NullStateProvider state;

    bool html(std::string_view h) {
        HtmlParseError e;
        ParseOptions o;
        o.strict = false;
        doc = parse_html(h, &symbols, o, &e);
        return static_cast<bool>(doc);
    }
    bool css(std::string_view c, DeclarationOrigin origin = DeclarationOrigin::Author) {
        auto s = std::make_unique<Stylesheet>();
        CssParseError e;
        if (!parse_stylesheet(c, false, s.get(), &e)) return false;
        engine.add_stylesheet(s.get(), origin);
        sheets.push_back(std::move(s));
        return true;
    }
    Element* id(std::string_view s) { return doc->get_element_by_id(s); }
    std::string value(std::string_view element_id, std::string_view prop) {
        ComputedStyle cs;
        engine.compute(*id(element_id), state, nullptr, &cs);
        return std::string(cs.get(prop));
    }
};

MatchedDeclaration make(const Declaration* d, DeclarationOrigin o, Specificity s,
                        int src, bool inl = false, int layer = kUnlayeredOrdinal) {
    MatchedDeclaration m;
    m.declaration = d;
    m.origin = o;
    m.specificity = s;
    m.source_index = src;
    m.is_inline = inl;
    m.layer_ordinal = layer;
    return m;
}

} // namespace

void test_cascade_rule_index_equivalence() {
    Fixture indexed, reference;
    const char* html = "<section class=parent><div id=a class='card hot hot' data-kind=one><span></span></div>"
                       "<button id=b class=card></button><p id=c class=notice></p><div id=d></div></section>";
    CHECK(indexed.html(html)); CHECK(reference.html(html));
    const std::vector<std::string> selectors = {
        "*", "div", "BUTTON", ".card", "#a.hot", ".hot.card", ":not(.hot)",
        "[data-kind=one]", ":is(.card,.notice)", ".parent > .card", ".hot + button",
        ":has(> span)", ".notice ~ div", ".card:not(button)", ".h\\6ft", "#\\61"
    };
    for (size_t i = 0; i < selectors.size(); ++i) {
        const std::string body = "{--hit" + std::to_string(i) + ":yes;color:rgb(" +
                                 std::to_string(i * 11) + ",10,30)}";
        CHECK(indexed.css(selectors[i] + body));
        // Wrapping the complete selector preserves its specificity and match,
        // but has no mandatory outer literal: it exercises the universal bucket.
        CHECK(reference.css(":is(" + selectors[i] + ")" + body));
    }
    std::string unrelated;
    for (int i = 0; i < 400; ++i) unrelated += ".unused" + std::to_string(i) + "{color:red}";
    CHECK(indexed.css(unrelated)); CHECK(reference.css(unrelated));
    const auto compare = [&] {
        for (const char* id : {"a", "b", "c", "d"}) {
            CHECK(indexed.value(id, "color") == reference.value(id, "color"));
            for (size_t i = 0; i < selectors.size(); ++i) {
                const auto property = "--hit" + std::to_string(i);
                CHECK(indexed.value(id, property) == reference.value(id, property));
            }
        }
    };
    compare();
    for (const char* classes : {"notice", "card hot hot", "", "unused399"}) {
        indexed.id("a")->set_attribute("class", classes);
        reference.id("a")->set_attribute("class", classes);
        compare();
    }
    // Added sheets must populate the index and invalidate cached matches.
    CHECK(indexed.css("#d{color:blue!important}"));
    CHECK(reference.css(":is(#d){color:blue!important}"));
    compare();
    indexed.engine.clear(); reference.engine.clear();
    CHECK(indexed.css("p{color:green}.notice{color:orange}"));
    CHECK(reference.css(":is(p){color:green}:is(.notice){color:orange}"));
    compare();
}

void test_cascade_order() {
    // Pinned Chrome expectations: check_pseudo_keywords_chrome.cjs.
    for (const char* keyword : {"inherit", "initial", "unset", "revert", "revert-layer"}) {
        Fixture f;
        CHECK(f.html("<div id=x></div>"));
        CHECK(f.css(std::string("#x{color:blue;padding-left:13px;font-size:32px;line-height:40px}") +
                    "#x::before{content:'x';color:" + keyword + ";padding-left:" + keyword +
                    ";font-size:" + keyword + ";line-height:" + keyword + "}"));
        ComputedStyle host, pseudo;
        f.engine.compute(*f.id("x"), f.state, nullptr, &host);
        CHECK(f.engine.compute_pseudo_element(*f.id("x"), "before", f.state, host, &pseudo));
        const bool initial = std::string_view(keyword) == "initial";
        CHECK(pseudo.get("color") == (initial ? "black" : "blue"));
        CHECK(pseudo.get("padding-left") == (std::string_view(keyword) == "inherit" ? "13px" : "0"));
        CHECK(pseudo.get("font-size") == (initial ? "16px" : "32px"));
        CHECK(pseudo.get("line-height") == (initial ? "normal" : "40px"));
        CHECK(pseudo.font_size_inherited() == !initial);
        CHECK(pseudo.line_height_inherited() == !initial);
    }
    for (bool layered : {false, true}) {
        Fixture f;
        CHECK(f.html("<div id=x></div>"));
        CHECK(f.css("#x{color:blue;padding-left:13px}"));
        if (layered) {
            CHECK(f.css("@layer first,second;"
                        "@layer first{#x::before{content:'x';color:green;font-size:24px;line-height:30px}}"
                        "@layer second{#x::before{color:revert-layer;font-size:revert-layer;line-height:revert-layer}}"));
        } else {
            CHECK(f.css("#x::before{content:'x';color:var(--missing, inherit);padding-left:var(--missing, inherit)}"));
        }
        ComputedStyle host, pseudo;
        f.engine.compute(*f.id("x"), f.state, nullptr, &host);
        CHECK(f.engine.compute_pseudo_element(*f.id("x"), "before", f.state, host, &pseudo));
        CHECK(pseudo.get("color") == (layered ? "green" : "blue"));
        if (layered) {
            CHECK(pseudo.get("font-size") == "24px");
            CHECK(pseudo.get("line-height") == "30px");
            CHECK(!pseudo.font_size_inherited());
            CHECK(!pseudo.line_height_inherited());
        } else {
            CHECK(pseudo.get("padding-left") == "13px");
        }
    }
    {
        Fixture f;
        CHECK(f.html("<div id=x style='margin-left:9px;--gap:4px;color:blue'>text</div>"));
        CHECK(f.css("#x{margin:var(--gap)!important;color:red;--gap:3px}"
                    "#x::before{content:'x';margin:var(--gap)}"));
        for (int pass = 0; pass < 2; ++pass) {
            const auto& matches = f.engine.collect_matches(*f.id("x"), f.state);
            CHECK(!matches.empty());
            for (const auto& match : matches)
                CHECK(match.property_id == CssPropertyRegistry::instance().id_of(match.declaration->property));
            ComputedStyle host, pseudo;
            f.engine.compute(*f.id("x"), f.state, nullptr, &host);
            CHECK(host.get("color") == "blue");
            CHECK(host.get("margin-left") == "4px");
            CHECK(host.is_important(CssPropertyRegistry::instance().id_of("margin-left")));
            CHECK(host.get("--gap") == "4px");
            CHECK(f.engine.compute_pseudo_element(*f.id("x"), "before", f.state, host, &pseudo));
            CHECK(pseudo.get("margin-left") == "4px");
            CHECK(pseudo.get("color") == "blue");
        }
        // Compiled match replacement must refresh IDs together with declarations.
        CHECK(f.css("#x{padding:5px;color:green!important}"));
        CHECK(f.value("x", "color") == "green");
        CHECK(f.value("x", "padding-left") == "5px");
    }
    // @supports selector(): a selector the engine parses is supported, one it
    // does not is not, and a `:` inside it is not a declaration's colon.
    for (const auto& [rule, expected] : std::vector<std::pair<const char*, const char*>>{
             {"@supports selector(#a:hover) { #a { color: red } }", "red"},
             {"@supports selector(:is(#a, .b) > span) { #a { color: red } }", "red"},
             {"@supports not selector(#a:hover) { #a { color: red } }", "green"},
             {"@supports selector(#a:::bogus) { #a { color: red } }", "green"},
             {"@supports (color: red) and selector(#a) { #a { color: red } }", "red"}}) {
        Fixture f;
        CHECK(f.html("<from id=a>x</from>"));
        CHECK(f.css(std::string("from { color: green }") + rule));
        CHECK(f.value("a", "color") == expected);
    }
    // Unknown blocks must not promote their contents to ordinary rules.
    // The same applies to non-grouping rules such as animation keyframes.
    for (const char* rule : {
             "@unknown { #a { color: red } }",
             "@unknown { @media all { #a { color: red } } }",
             "@media all { @unknown { #a { color: red } } }",
             "@supports (display: block) { @unknown { #a { color: red } } }",
             "@layer theme { @unknown { #a { color: red !important } } }",
             "@keyframes fade { from { color: red } to { color: blue } }"}) {
        Fixture f;
        CHECK(f.html("<from id=a>x</from>"));
        CHECK(f.css(std::string("from { color: green }") + rule));
        CHECK(f.value("a", "color") == "green");
        // Adding a later valid sheet must invalidate cached matches normally.
        CHECK(f.css("@media all { #a { color: blue } }"));
        CHECK(f.value("a", "color") == "blue");
    }
    Declaration normal{"color", "red", false};
    Declaration important{"color", "blue", true};

    // ---- !important is the dominant axis
    {
        auto a = make(&normal, DeclarationOrigin::Author, {1, 0, 0}, 99);
        auto b = make(&important, DeclarationOrigin::UserAgent, {0, 0, 0}, 0);
        CHECK(compare_for_cascade(a, b) < 0);
    }
    // ---- normal origin order is UA < User < Author
    {
        auto ua = make(&normal, DeclarationOrigin::UserAgent, {1, 0, 0}, 0);
        auto author = make(&normal, DeclarationOrigin::Author, {0, 0, 0}, 0);
        CHECK(compare_for_cascade(ua, author) < 0);
    }
    // ---- !important REVERSES it: Author < User < UA
    {
        auto ua = make(&important, DeclarationOrigin::UserAgent, {0, 0, 0}, 0);
        auto author = make(&important, DeclarationOrigin::Author, {1, 0, 0}, 0);
        CHECK(compare_for_cascade(author, ua) < 0);
    }
    // ---- specificity, then source order, then in-rule order
    {
        auto lo = make(&normal, DeclarationOrigin::Author, {0, 1, 0}, 0);
        auto hi = make(&normal, DeclarationOrigin::Author, {1, 0, 0}, 0);
        CHECK(compare_for_cascade(lo, hi) < 0);
        auto first = make(&normal, DeclarationOrigin::Author, {0, 1, 0}, 0);
        auto later = make(&normal, DeclarationOrigin::Author, {0, 1, 0}, 5);
        CHECK(compare_for_cascade(first, later) < 0);
        auto d0 = make(&normal, DeclarationOrigin::Author, {0, 1, 0}, 3);
        auto d1 = make(&normal, DeclarationOrigin::Author, {0, 1, 0}, 3);
        d1.in_rule_index = 1;
        CHECK(compare_for_cascade(d0, d1) < 0);
    }
    // ---- inline beats any selector for NORMAL declarations
    {
        auto sel = make(&normal, DeclarationOrigin::Author, {9, 9, 9}, 0);
        auto inl = make(&normal, DeclarationOrigin::Author, {0, 0, 0}, 0, true);
        CHECK(compare_for_cascade(sel, inl) < 0);
    }
    // ---- layer axis, normal: LATER layer wins; unlayered beats all layers
    {
        auto early = make(&normal, DeclarationOrigin::Author, {0, 1, 0}, 0, false, 1);
        auto late = make(&normal, DeclarationOrigin::Author, {0, 1, 0}, 0, false, 2);
        CHECK(compare_for_cascade(early, late) < 0);
        auto unlayered = make(&normal, DeclarationOrigin::Author, {0, 0, 0}, 0);
        CHECK(compare_for_cascade(late, unlayered) < 0);
    }
    // ---- layer axis, !important: REVERSED — EARLIER layer wins, unlayered LOSES
    {
        auto early = make(&important, DeclarationOrigin::Author, {0, 1, 0}, 0, false, 1);
        auto late = make(&important, DeclarationOrigin::Author, {0, 1, 0}, 0, false, 2);
        CHECK(compare_for_cascade(late, early) < 0);
        auto unlayered = make(&important, DeclarationOrigin::Author, {9, 9, 9}, 0);
        CHECK(compare_for_cascade(unlayered, late) < 0);
    }
    // ---- a style attribute is settled before layers, !important or not
    for (const Declaration* d : {&normal, &important}) {
        auto inl = make(d, DeclarationOrigin::Author, {0, 0, 0}, 0, true);
        auto layered = make(d, DeclarationOrigin::Author, {0, 0, 0}, 0, false, 3);
        CHECK(compare_for_cascade(layered, inl) < 0);
    }
}

// Every result is Chrome's.
void test_cascade_nested_layers() {
    const auto color = [](const char* css) {
        Fixture f;
        CHECK(f.html("<b id=a>x</b>"));
        CHECK(f.css(css));
        return f.value("a", "color");
    };
    // Rules directly in a layer come after its nested layers, wherever written.
    CHECK_EQ(color("@layer o{#a{color:red} @layer i{#a{color:blue}}}"), "red");
    CHECK_EQ(color("@layer o{@layer i{#a{color:blue}} #a{color:red}}"), "red");
    CHECK_EQ(color("@layer o{#a{color:red} @layer{#a{color:blue}}}"), "red");
    // Importance turns that around, like the order of the layers themselves.
    CHECK_EQ(color("@layer o{#a{color:red!important} @layer i{#a{color:blue!important}}}"), "blue");
    // A nested layer stays inside its parent's place among the outer ones.
    CHECK_EQ(color("@layer u.x{#a{color:red}} @layer v{#a{color:blue}} @layer u.y{#a{color:lime}}"), "blue");
    CHECK_EQ(color("@layer q.i{#a{color:red}} @layer r{#a{color:blue}} @layer q{#a{color:lime}}"), "blue");
    CHECK_EQ(color("@layer z.b,z.a; @layer z.a{#a{color:red}} @layer z.b{#a{color:blue}}"), "red");
    CHECK_EQ(color("@layer t{@layer i{#a{color:red}} #a{color:revert-layer}}"), "red");
}

// A custom property is cascaded like any other: importance first.
void test_cascade_custom_property_importance() {
    const auto color = [](const char* css, const char* inline_style) {
        Fixture f;
        CHECK(f.html(std::string("<b id=a style='") + inline_style + "'>x</b>"));
        CHECK(f.css(std::string("#a{color:var(--c)}") + css));
        return f.value("a", "color");
    };
    CHECK_EQ(color("#a{--c:red!important}", "--c:blue"), "red");
    CHECK_EQ(color("#a{--c:red!important}", "--c:blue!important"), "blue");
    CHECK_EQ(color("#a{--c:red}", "--c:blue"), "blue");
    CHECK_EQ(color("#a{--c:red}", "--c:lime!important;--c:blue"), "lime");
    CHECK_EQ(color("#a{--c:red!important;--d:lime}", "--d:blue"), "red");
}

// CSS Color Adjustment 1 §3.2 light-dark(): the host's scheme picks the
// branch unless the element's own `color-scheme` settles it.
void test_cascade_light_dark() {
    {
        Fixture f;
        CHECK(f.html("<div id=a>x</div>"));
        CHECK(f.css("#a { color: light-dark(red, blue); background-color: LIGHT-DARK( #111 , #eee ) }"));
        CHECK(f.value("a", "color") == "red");
        CHECK(f.value("a", "background-color") == "#111");
        MediaContext m = f.engine.media_context();
        m.color_scheme = ColorScheme::Dark;
        f.engine.set_media_context(m);
        CHECK(f.value("a", "color") == "blue");
        CHECK(f.value("a", "background-color") == "#eee");
    }
    // The element's color-scheme wins over the host's preference when it
    // names one scheme; `light dark` leaves the choice to the host; `only`
    // forces it.
    for (const auto& [scheme, host_dark, expected] :
         std::vector<std::tuple<const char*, bool, const char*>>{
             {"dark", false, "blue"},
             {"light", true, "red"},
             {"only light", true, "red"},
             {"light dark", true, "blue"},
             {"light dark", false, "red"},
             {"normal", true, "blue"}}) {
        Fixture f;
        CHECK(f.html("<div id=a>x</div>"));
        CHECK(f.css(std::string("#a { color-scheme: ") + scheme + "; color: light-dark(red, blue) }"));
        MediaContext m = f.engine.media_context();
        m.color_scheme = host_dark ? ColorScheme::Dark : ColorScheme::Light;
        f.engine.set_media_context(m);
        CHECK(f.value("a", "color") == expected);
    }
    // color-scheme is inherited: a child of a dark parent picks the dark branch.
    {
        Fixture f;
        CHECK(f.html("<div id=p><div id=a>x</div></div>"));
        CHECK(f.css("#p { color-scheme: dark } #a { color: light-dark(red, blue) }"));
        ComputedStyle parent;
        f.engine.compute(*f.id("p"), f.state, nullptr, &parent);
        ComputedStyle child;
        f.engine.compute(*f.id("a"), f.state, &parent, &child);
        CHECK(child.get("color") == "blue");
    }
    // Through a custom property, nested, and inside another function; and a
    // call with the wrong arity is left for the value parser to reject.
    {
        Fixture f;
        CHECK(f.html("<div id=a>x</div>"));
        CHECK(f.css("#a { --c: light-dark(red, blue); color: var(--c);"
                    "     border-color: light-dark(light-dark(#1, #2), #3);"
                    "     background-color: color-mix(in srgb, light-dark(red, blue) 50%, white);"
                    "     outline-color: light-dark(red) }"));
        CHECK(f.value("a", "color") == "red");
        CHECK(f.value("a", "border-top-color") == "#1");
        CHECK(f.value("a", "background-color") == "color-mix(in srgb, red 50%, white)");
        CHECK(f.value("a", "outline-color") == "light-dark(red)");
        MediaContext m = f.engine.media_context();
        m.color_scheme = ColorScheme::Dark;
        f.engine.set_media_context(m);
        CHECK(f.value("a", "color") == "blue");
        CHECK(f.value("a", "border-top-color") == "#3");
    }
    // The resolver on its own: identifiers that merely end in the name are
    // not calls.
    {
        std::string out;
        CHECK(!resolve_light_dark("xlight-dark(a, b)", true, &out));
        CHECK(resolve_light_dark("light-dark(a, b) light-dark(c, d)", true, &out));
        CHECK(out == "b d");
    }
}

// CSS Cascade 6 §2.5 @scope: a rule inside applies under the root, not at or
// under a limit; `:scope` is the root; the root list, nesting and @media.
void test_cascade_scope() {
    Fixture f;
    CHECK(f.html("<div class=card id=card><p id=a>x</p><div class=content id=content><p id=c>y</p></div>"
                 "<div class=card id=inner><p id=d>z</p></div></div><p id=b>w</p>"
                 "<section id=sec><div class=item id=item>i</div></section>"));
    CHECK(f.css("p { color: green } div { border-color: green }"
                "@scope (.card) to (.content) { p { color: red } :scope { border-color: red } }"
                "@scope (section) { .item { color: blue } }"
                "@scope (.card) { @scope (.card) { #d { color: purple } } }"
                "@media all { @scope (#sec) { .item { border-color: blue } } }"
                "@scope { #b { border-color: black } }"));
    CHECK(f.value("a", "color") == "red");        // under .card
    CHECK(f.value("b", "color") == "green");      // outside any card
    CHECK(f.value("c", "color") == "green");      // under the .content limit
    CHECK(f.value("card", "border-top-color") == "red");     // :scope is the root itself
    CHECK(f.value("content", "border-top-color") == "green");
    CHECK(f.value("item", "color") == "blue");
    CHECK(f.value("item", "border-top-color") == "blue");    // through @media
    CHECK(f.value("d", "color") == "purple");     // nested scopes both hold (the inner card is a card)
    CHECK(f.value("a", "border-top-color") != "red");    // :scope is the root alone
    CHECK(f.value("b", "border-top-color") == "black");      // a bare @scope roots at the document
    // @scope is no longer an unsupported rule.
    bool listed = false;
    for (const auto& n : f.engine.unsupported_at_rules()) if (n == "scope") listed = true;
    CHECK(!listed);
    // Pseudo-element rules use the same scope boundary and proximity ordering.
    {
        Fixture p;
        CHECK(p.html("<div class=outer><div class=inner><p id=target></p></div></div>"));
        CHECK(p.css("@scope (.inner){p::before{content:'inner';color:red}}"
                    "@scope (.outer){p::before{content:'outer';color:blue}}"));
        ComputedStyle host, pseudo;
        p.engine.compute(*p.id("target"), p.state, nullptr, &host);
        CHECK(p.engine.compute_pseudo_element(*p.id("target"), "before", p.state, host, &pseudo));
        CHECK(pseudo.get("color") == "red");
        CHECK(pseudo.get("content") == "\"inner\"");
    }
}

void test_cascade_nesting() {
    // Nested declarations copy each parent selector, including pseudos, while
    // an explicit & matches only the parent's real-element alternatives.
    for (const auto& test : std::vector<std::tuple<const char*, const char*, const char*>>{
             {".target,.target::before{content:'x';color:blue;@media all{color:red}}", "red", "red"},
             {".target,.target::before{content:'x';color:blue;&{color:red}}", "red", "blue"},
             {".target,.target::before{content:'x';color:blue;@media all{&{color:red}}color:lime}", "lime", "lime"},
             {".target::before{content:'x';color:blue;@media all{color:red}color:lime}", "black", "lime"},
             {"#absent::before,.target{&{color:red}}.target.target{color:blue}", "blue", nullptr}}) {
        Fixture f;
        CHECK(f.html("<p id=target class=target></p>"));
        CHECK(f.css(std::string(".target{color:black}") + std::get<0>(test)));
        ComputedStyle host, pseudo;
        f.engine.compute(*f.id("target"), f.state, nullptr, &host);
        CHECK_EQ(std::string(host.get("color")), std::get<1>(test));
        if (std::get<2>(test)) {
            CHECK(f.engine.compute_pseudo_element(*f.id("target"), "before", f.state, host, &pseudo));
            CHECK_EQ(std::string(pseudo.get("color")), std::get<2>(test));
        }
    }
    // A sheet containing only pseudos still advances document source order.
    {
        Fixture f;
        CHECK(f.html("<p id=target></p>"));
        CHECK(f.css("p::before{content:'x';color:blue;@media all{color:red}}"));
        CHECK(f.css("p::before{color:lime}"));
        ComputedStyle host, pseudo;
        f.engine.compute(*f.id("target"), f.state, nullptr, &host);
        CHECK(f.engine.compute_pseudo_element(*f.id("target"), "before", f.state, host, &pseudo));
        CHECK(pseudo.get("color") == "lime");
    }
    // Repeated parent references must not create unbounded generated text.
    // A following independent rule still compiles after the bounded subtree.
    {
        Fixture f;
        CHECK(f.html("<p id=target></p>"));
        std::string css = ".absent{";
        for (int i = 0; i < 24; ++i) css += "&&{";
        css += "color:red;";
        for (int i = 0; i < 25; ++i) css += '}';
        css += "#target{color:blue}";
        CHECK(f.css(css));
        CHECK(f.value("target", "color") == "blue");
    }
}

void test_cascade_compute() {
    {
        Fixture f;
        CHECK(f.html("<div id=p></div>"));
        ComputedStyle parent;
        const std::string base = "padding:var(--edge);width:attr(data-w px);"
                                 "height:env(safe-area-inset-left)";
        for (int i = 0; i < 180; ++i) {
            if (i == 170) f.engine.clear();
            std::string text = base;
            if (i < 140) text += ";--unused:" + std::to_string(i); // bounded eviction
            else if (i % 3 == 0) text += ";/*" + std::string(5000, 'x') + "*/"; // uncached
            f.id("p")->set_attribute("style", text);
            f.id("p")->set_attribute("data-w", std::to_string(i + 20));
            parent.set("--edge", std::to_string(i % 5 + 1) + "px");
            const std::string inset = std::to_string(i % 7) + "px";
            f.engine.set_env("safe-area-inset-left", inset);
            ComputedStyle cached, expected;
            f.engine.compute(*f.id("p"), f.state, &parent, &cached);
            CascadeEngine fresh;
            fresh.set_env("safe-area-inset-left", inset);
            fresh.compute(*f.id("p"), f.state, &parent, &expected);
            std::vector<int> changed;
            bool unattributed = false;
            CHECK(!cached.differs_from(expected, &changed, &unattributed));
            CHECK(cached.get("width") == std::to_string(i + 20) + "px");
            CHECK(cached.get("height") == inset);
        }
    }
    {
        Fixture f;
        CHECK(f.html("<div id=p><button id=b>label</button><input id=i><select id=s></select>"
                     "<textarea id=t></textarea></div>"));
        CHECK(f.css(user_agent_stylesheet_source(), DeclarationOrigin::UserAgent));
        CHECK(f.css("#p{letter-spacing:3px;word-spacing:4px;text-transform:uppercase;"
                    "text-indent:5px;text-shadow:1px 1px red}"));
        ComputedStyle parent;
        f.engine.compute(*f.id("p"),f.state,nullptr,&parent);
        for (const char* id : {"b","i","s","t"}) {
            ComputedStyle child;
            f.engine.compute(*f.id(id),f.state,&parent,&child);
            CHECK(child.get("letter-spacing") == "normal");
            CHECK(child.get("word-spacing") == "normal");
            CHECK(child.get("text-transform") == "none");
            CHECK(child.get("text-indent") == "0");
            CHECK(child.get("text-shadow") == "none");
        }
        CHECK(f.css("button,input,select,textarea{letter-spacing:inherit;word-spacing:inherit;"
                    "text-transform:inherit;text-indent:inherit;text-shadow:inherit}"));
        for (const char* id : {"b","i","s","t"}) {
            ComputedStyle child;
            f.engine.compute(*f.id(id),f.state,&parent,&child);
            for (const char* property : {"letter-spacing","word-spacing","text-transform",
                                          "text-indent","text-shadow"})
                CHECK(child.get(property) == parent.get(property));
        }
    }
    // ---- specificity resolves competing rules
    {
        Fixture f;
        CHECK(f.html("<div id=a class=box>x</div>"));
        CHECK(f.css("div { color: red } .box { color: green } #a { color: blue }"));
        CHECK(f.value("a", "color") == "blue");
    }
    // ---- source order breaks a specificity tie
    {
        Fixture f;
        CHECK(f.html("<div id=a class=box>x</div>"));
        CHECK(f.css(".box { color: red } .box { color: green }"));
        CHECK(f.value("a", "color") == "green");
    }
    // ---- !important overrides a more specific normal rule
    {
        Fixture f;
        CHECK(f.html("<div id=a class=box>x</div>"));
        CHECK(f.css(".box { color: red !important } #a { color: blue }"));
        CHECK(f.value("a", "color") == "red");
    }
    // ---- author beats UA for normal; UA beats author for !important
    {
        Fixture f;
        CHECK(f.html("<div id=a>x</div>"));
        CHECK(f.css("div { color: gray }", DeclarationOrigin::UserAgent));
        CHECK(f.css("div { color: black }", DeclarationOrigin::Author));
        CHECK(f.value("a", "color") == "black");

        Fixture g;
        CHECK(g.html("<div id=a>x</div>"));
        CHECK(g.css("div { color: gray !important }", DeclarationOrigin::UserAgent));
        CHECK(g.css("div { color: black !important }", DeclarationOrigin::Author));
        CHECK(g.value("a", "color") == "gray");
    }
    // ---- inline beats selectors; !important beats inline
    {
        Fixture f;
        CHECK(f.html("<div id=a style='color: purple'>x</div>"));
        CHECK(f.css("#a { color: blue }"));
        CHECK(f.value("a", "color") == "purple");

        Fixture g;
        CHECK(g.html("<div id=a style='color: purple'>x</div>"));
        CHECK(g.css("#a { color: blue !important }"));
        CHECK(g.value("a", "color") == "blue");
    }
    // ---- a shorthand in an inline style expands, like one in a rule
    {
        // Stylesheet rules are expanded once at compile time; inline styles
        // reached the cascade unexpanded, so `style="margin: 0"` set a `margin`
        // slot nothing reads while the UA sheet's already-expanded
        // `p { margin: 1em 0 }` longhands kept the element. Every
        // `<p style="margin:0">` in the corpus sat 16px too low.
        Fixture f;
        CHECK(f.html("<div id=a style='margin: 0'>x</div>"));
        CHECK(f.css("#a { margin-top: 7px; margin-left: 7px }"));
        CHECK(f.value("a", "margin-top") == "0");
        CHECK(f.value("a", "margin-left") == "0");

        // Source order still decides between an inline longhand and the
        // expansion of an inline shorthand, which is the whole reason
        // expansion happens at cascade time rather than at read time.
        Fixture g;
        CHECK(g.html("<div id=a style='margin: 1px; margin-left: 9px'>x</div>"));
        CHECK(g.value("a", "margin-left") == "9px");
        CHECK(g.value("a", "margin-top") == "1px");

        Fixture h;
        CHECK(h.html("<div id=a style='margin-left: 9px; margin: 1px'>x</div>"));
        CHECK(h.value("a", "margin-left") == "1px");
    }
    // ---- the parsed-value memo tracks the string it describes
    {
        // A memo that outlives its value is worse than no memo. These pin the
        // invalidation, because the win it buys (2.1x on a layout pass) is only
        // safe if a rewritten slot re-parses.
        Fixture f;
        CHECK(f.html("<div id=a>x</div>"));
        CHECK(f.css("#a { width: 10px }"));
        ComputedStyle cs;
        f.engine.compute(*f.id("a"), f.state, nullptr, &cs);

        const int width_id = CssPropertyRegistry::instance().id_of("width");
        const CssValue* first = cs.parsed(width_id);
        CHECK(first != nullptr);
        // The same slot read twice is the same object: that is the whole point.
        CHECK(cs.parsed(width_id) == first);

        CHECK(first->kind() == CssValueKind::Length);
        CHECK(static_cast<const CssLength&>(*first).value == 10);

        // Rewriting the slot re-parses. Asserted on the VALUE, not on pointer
        // identity: the old parse is freed, and the allocator is free to hand
        // the same address back — an inequality check here passed for the wrong
        // reason and then failed for the wrong reason too.
        cs.set(width_id, "20px");
        const CssValue* second = cs.parsed(width_id);
        CHECK(second != nullptr && second->kind() == CssValueKind::Length);
        CHECK(static_cast<const CssLength&>(*second).value == 20);

        // An unset slot falls back to the initial value, and its memo goes with
        // it rather than continuing to describe the removed one.
        cs.unset(width_id);
        const CssValue* third = cs.parsed(width_id);
        CHECK(third == nullptr || third->kind() != CssValueKind::Length ||
              static_cast<const CssLength&>(*third).value != 20);
    }
    // ---- initial values fill everything unset
    {
        Fixture f;
        CHECK(f.html("<div id=a>x</div>"));
        CHECK(f.css("#a { color: red }"));
        CHECK(f.value("a", "display") == "inline");
        CHECK(f.value("a", "position") == "static");
    }
    // ---- inheritance: inherited properties flow down, others do not
    {
        Fixture f;
        CHECK(f.html("<div id=p><span id=c>x</span></div>"));
        CHECK(f.css("#p { color: red; width: 100px }"));
        ComputedStyle parent, child;
        f.engine.compute(*f.id("p"), f.state, nullptr, &parent);
        f.engine.compute(*f.id("c"), f.state, &parent, &child);
        CHECK(parent.get("color") == "red");
        CHECK(child.get("color") == "red");
        CHECK(parent.get("width") == "100px");
        CHECK(child.get("width") == "auto");
    }
    // ---- an explicit child declaration wins over an inherited value
    {
        Fixture f;
        CHECK(f.html("<div id=p><span id=c>x</span></div>"));
        CHECK(f.css("#p { color: red } #c { color: blue }"));
        ComputedStyle parent, child;
        f.engine.compute(*f.id("p"), f.state, nullptr, &parent);
        f.engine.compute(*f.id("c"), f.state, &parent, &child);
        CHECK(child.get("color") == "blue");
    }
    // ---- custom properties inherit, and can come from inline
    {
        Fixture f;
        CHECK(f.html("<div id=p><span id=c style='--local: 2'>x</span></div>"));
        CHECK(f.css("#p { --brand: #f00 }"));
        ComputedStyle parent, child;
        f.engine.compute(*f.id("p"), f.state, nullptr, &parent);
        f.engine.compute(*f.id("c"), f.state, &parent, &child);
        CHECK(parent.get("--brand") == "#f00");
        CHECK(child.get("--brand") == "#f00");
        CHECK(child.get("--local") == "2");
    }
    // ---- combinators and structural pseudo-classes participate
    {
        Fixture f;
        CHECK(f.html("<ul id=l><li id=one>1</li><li id=two>2</li></ul>"));
        CHECK(f.css("ul li { color: red } li:nth-child(2) { color: green }"));
        CHECK(f.value("one", "color") == "red");
        CHECK(f.value("two", "color") == "green");
    }
    // ---- collect_matches returns the trace in cascade order, last wins
    {
        Fixture f;
        CHECK(f.html("<div id=a class=box>x</div>"));
        CHECK(f.css("div { color: red } .box { color: green } #a { color: blue }"));
        auto m = f.engine.collect_matches(*f.id("a"), f.state);
        CHECK(m.size() == 3);
        CHECK(m[0].selector_text == "div");
        CHECK(m[2].selector_text == "#a");
        CHECK(m[2].declaration->value_text == "blue");
    }
}
