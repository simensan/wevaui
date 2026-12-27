#include "check.h"
#include "weva/cascade.h"
#include "weva/dom.h"
#include "weva/html.h"
#include <memory>
#include <string>

using namespace weva;

namespace {
struct P {
    SymbolTable symbols;
    Ref<Document> doc;
    std::vector<std::unique_ptr<Stylesheet>> sheets;
    CascadeEngine engine;
    NullStateProvider state;

    bool html(std::string_view h) {
        HtmlParseError e; ParseOptions o; o.strict = false;
        doc = parse_html(h, &symbols, o, &e);
        return static_cast<bool>(doc);
    }
    bool css(std::string_view c) {
        auto s = std::make_unique<Stylesheet>();
        CssParseError e;
        if (!parse_stylesheet(c, false, s.get(), &e)) return false;
        engine.add_stylesheet(s.get(), DeclarationOrigin::Author);
        sheets.push_back(std::move(s));
        return true;
    }
    Element* id(std::string_view s) { return doc->get_element_by_id(s); }
};
} // namespace

void test_pseudo_elements() {
    // ---- a ::before rule produces a style; an element with no rule does not
    {
        P p;
        CHECK(p.html("<div id=a>x</div><div id=b>y</div>"));
        CHECK(p.css("#a::before { content: '>'; color: red }"));
        ComputedStyle host, pseudo;
        p.engine.compute(*p.id("a"), p.state, nullptr, &host);
        CHECK(p.engine.compute_pseudo_element(*p.id("a"), "before", p.state, host, &pseudo));
        CHECK(pseudo.get("color") == "red");

        ComputedStyle host_b, pseudo_b;
        p.engine.compute(*p.id("b"), p.state, nullptr, &host_b);
        // No rule targets #b::before — that means NO BOX, not an empty one.
        CHECK(!p.engine.compute_pseudo_element(*p.id("b"), "before", p.state, host_b, &pseudo_b));
    }

    // ---- ::before and ::after are separate buckets
    {
        P p;
        CHECK(p.html("<div id=a>x</div>"));
        CHECK(p.css("#a::before { content: 'B' } #a::after { content: 'A' }"));
        ComputedStyle host, before, after;
        p.engine.compute(*p.id("a"), p.state, nullptr, &host);
        CHECK(p.engine.compute_pseudo_element(*p.id("a"), "before", p.state, host, &before));
        CHECK(p.engine.compute_pseudo_element(*p.id("a"), "after", p.state, host, &after));
        std::string text;
        CHECK(CascadeEngine::resolve_pseudo_content(before, &text) && text == "B");
        CHECK(CascadeEngine::resolve_pseudo_content(after, &text) && text == "A");
    }

    // ---- a pseudo inherits from its ORIGINATING element, not the host's parent
    {
        P p;
        CHECK(p.html("<div id=outer><div id=a>x</div></div>"));
        CHECK(p.css("#outer { color: blue } #a { color: green } #a::before { content: 'x' }"));
        ComputedStyle outer, host, pseudo;
        p.engine.compute(*p.id("outer"), p.state, nullptr, &outer);
        p.engine.compute(*p.id("a"), p.state, &outer, &host);
        CHECK(host.get("color") == "green");
        CHECK(p.engine.compute_pseudo_element(*p.id("a"), "before", p.state, host, &pseudo));
        CHECK(pseudo.get("color") == "green");   // from #a, not #outer
    }

    // ---- an explicit pseudo declaration beats the inherited value
    {
        P p;
        CHECK(p.html("<div id=a>x</div>"));
        CHECK(p.css("#a { color: green } #a::before { content: 'x'; color: red }"));
        ComputedStyle host, pseudo;
        p.engine.compute(*p.id("a"), p.state, nullptr, &host);
        CHECK(p.engine.compute_pseudo_element(*p.id("a"), "before", p.state, host, &pseudo));
        CHECK(pseudo.get("color") == "red");
    }

    // ---- non-inherited properties fall to their initial, not the host's value
    {
        P p;
        CHECK(p.html("<div id=a>x</div>"));
        CHECK(p.css("#a { width: 100px } #a::before { content: 'x' }"));
        ComputedStyle host, pseudo;
        p.engine.compute(*p.id("a"), p.state, nullptr, &host);
        CHECK(p.engine.compute_pseudo_element(*p.id("a"), "before", p.state, host, &pseudo));
        CHECK(host.get("width") == "100px");
        CHECK(pseudo.get("width") == "auto");
    }

    // ---- a pseudo participates in the host's var() namespace
    {
        P p;
        CHECK(p.html("<div id=a>x</div>"));
        CHECK(p.css("#a { --accent: #0f0 } #a::before { content: 'x'; color: var(--accent) }"));
        ComputedStyle host, pseudo;
        p.engine.compute(*p.id("a"), p.state, nullptr, &host);
        CHECK(p.engine.compute_pseudo_element(*p.id("a"), "before", p.state, host, &pseudo));
        CHECK(pseudo.get("color") == "#0f0");
    }

    // ---- combinators and descendant selectors work on the originating element
    {
        P p;
        CHECK(p.html("<ul id=l><li id=one>1</li><li id=two>2</li></ul>"));
        CHECK(p.css("ul li::before { content: '-' } li:nth-child(2)::before { content: '+' }"));
        ComputedStyle h1, h2, p1, p2;
        p.engine.compute(*p.id("one"), p.state, nullptr, &h1);
        p.engine.compute(*p.id("two"), p.state, nullptr, &h2);
        CHECK(p.engine.compute_pseudo_element(*p.id("one"), "before", p.state, h1, &p1));
        CHECK(p.engine.compute_pseudo_element(*p.id("two"), "before", p.state, h2, &p2));
        std::string t;
        CHECK(CascadeEngine::resolve_pseudo_content(p1, &t) && t == "-");
        CHECK(CascadeEngine::resolve_pseudo_content(p2, &t) && t == "+");
    }

    // ---- specificity applies within a pseudo bucket
    {
        P p;
        CHECK(p.html("<div id=a class=c>x</div>"));
        CHECK(p.css("div::before { content: 'd' } .c::before { content: 'c' } #a::before { content: 'i' }"));
        ComputedStyle host, pseudo;
        p.engine.compute(*p.id("a"), p.state, nullptr, &host);
        CHECK(p.engine.compute_pseudo_element(*p.id("a"), "before", p.state, host, &pseudo));
        std::string t;
        CHECK(CascadeEngine::resolve_pseudo_content(pseudo, &t) && t == "i");
    }

    // ---- content resolution: `none`/`normal` suppress the box, `""` does not
    {
        P p;
        CHECK(p.html("<div id=a>x</div><div id=b>y</div><div id=c>z</div>"));
        CHECK(p.css("#a::before { content: none } #b::before { content: '' }"
                    "#c::before { content: attr(data-x) }"));
        ComputedStyle h, ps;
        std::string t;

        p.engine.compute(*p.id("a"), p.state, nullptr, &h);
        CHECK(p.engine.compute_pseudo_element(*p.id("a"), "before", p.state, h, &ps));
        CHECK(!CascadeEngine::resolve_pseudo_content(ps, &t));      // none -> no box

        p.engine.compute(*p.id("b"), p.state, nullptr, &h);
        CHECK(p.engine.compute_pseudo_element(*p.id("b"), "before", p.state, h, &ps));
        CHECK(CascadeEngine::resolve_pseudo_content(ps, &t) && t.empty());  // "" -> empty box

        // A missing attribute reads as the empty string, and that is a box.
        p.engine.compute(*p.id("c"), p.state, nullptr, &h);
        CHECK(p.engine.compute_pseudo_element(*p.id("c"), "before", p.state, h, &ps));
        CHECK(CascadeEngine::resolve_pseudo_content(ps, &t) && t.empty());
    }

    // ---- pseudo rules must NOT leak into ordinary element matching
    {
        P p;
        CHECK(p.html("<div id=a>x</div>"));
        CHECK(p.css("#a::before { color: red }"));
        ComputedStyle host;
        p.engine.compute(*p.id("a"), p.state, nullptr, &host);
        CHECK(host.get("color") != "red");
        CHECK(p.engine.collect_matches(*p.id("a"), p.state).empty());
    }
}

// The values are getComputedStyle(host, '::before') in Chrome.
void test_pseudo_cascade_like_an_element() {
    const auto value = [](const char* css, const char* property, const char* attributes = "") {
        P p;
        CHECK(p.html(std::string("<div id=o data-b=3><div id=a ") + attributes + ">x</div></div>"));
        CHECK(p.css(std::string("#a::before{content:''}") + css));
        ComputedStyle outer, host, pseudo;
        p.engine.compute(*p.id("o"), p.state, nullptr, &outer);
        p.engine.compute(*p.id("a"), p.state, &outer, &host);
        CHECK(p.engine.compute_pseudo_element(*p.id("a"), "before", p.state, host, &pseudo));
        return std::string(pseudo.get(property));
    };
    // Logical sides, by the host's direction and in cascade order.
    CHECK_EQ(value("#a::before{margin-inline-start:5px}", "margin-left"), "5px");
    CHECK_EQ(value("#a{direction:rtl} #a::before{margin-inline-start:5px}", "margin-right"), "5px");
    CHECK_EQ(value("#a::before{margin-inline-start:5px;margin-left:9px}", "margin-left"), "9px");
    CHECK_EQ(value("#a::before{margin-left:9px;margin-inline-start:5px}", "margin-left"), "5px");
    CHECK_EQ(value("#a::before{inset-inline-start:0}", "left"), "0");
    // A shorthand holding var() takes its own place in the cascade.
    CHECK_EQ(value("#a{--c:red} #a::before{border:1px solid var(--c);border-left:none}", "border-left-style"), "none");
    CHECK_EQ(value("#a{--c:red} #a::before{border:1px solid var(--c);border-left:none}", "border-right-style"), "solid");
    // attr() reads the host; a string stays one token whatever it holds.
    CHECK_EQ(value("#a::before{width:attr(data-w px,7px)}", "width", "data-w=33"), "33px");
    CHECK_EQ(value("#a::before{width:attr(data-w px,7px)}", "width"), "7px");
    CHECK_EQ(value("#a::before{content:attr(data-b)}", "content", "data-b=3"), "\"3\"");
    CHECK_EQ(value("#a::before{content:attr(data-b)}", "content"), "\"\"");
    CHECK_EQ(value("#a::before{content:attr(data-b,\"none\")}", "content"), "\"none\"");
    CHECK_EQ(value("#a::before{content:'[' attr(data-b) counter(x)}", "content", "data-b='q\"\\z'"),
             "\"[\" \"q\\\"\\\\z\" counter(x)");
    CHECK_EQ(value("#a::before{content:'attr(data-b)'}", "content", "data-b=3"), "\"attr(data-b)\"");
    // Through a custom property it reads the element that declares it.
    CHECK_EQ(value("#a{--b:attr(data-b)} #a::before{content:var(--b)}", "content", "data-b=4"), "\"4\"");
    CHECK_EQ(value("#a::before{--b:attr(data-b);content:var(--b)}", "content", "data-b=4"), "\"4\"");
    CHECK_EQ(value("#o{--b:attr(data-b)} #a::before{content:var(--b)}", "content", "data-b=4"), "\"3\"");
    CHECK_EQ(value("#a::before{padding-top:env(nope,4px)}", "padding-top"), "4px");
    CHECK_EQ(value("@property --r{syntax:'<length>';inherits:false;initial-value:5px}"
                   "#a{--r:9px} #a::before{width:var(--r)}", "width"), "5px");
}
