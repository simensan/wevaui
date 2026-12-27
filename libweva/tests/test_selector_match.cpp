#include "check.h"
#include "weva/component_scoping.h"
#include "weva/css_rule.h"
#include "weva/dom.h"
#include "weva/html.h"
#include "weva/selector.h"
#include <chrono>
#include <string>

using namespace weva;

namespace {

struct FakeState : ElementStateProvider {
    const Element* hovered = nullptr;
    ElementState state_of(const Element& e) const override {
        return (&e == hovered) ? ElementState::Hover : ElementState::None;
    }
};

struct M {
    SymbolTable symbols;
    Ref<Document> doc;
    NullStateProvider null_state;

    bool load(std::string_view html) {
        HtmlParseError e;
        ParseOptions o;
        o.strict = false;
        doc = parse_html(html, &symbols, o, &e);
        return static_cast<bool>(doc);
    }
    Element* id(std::string_view s) { return doc->get_element_by_id(s); }

    bool match(std::string_view sel, Element* e, const ElementStateProvider* st = nullptr) {
        CompiledSelector cs;
        SelectorParseError pe;
        if (!parse_selector(sel, &cs, &pe)) return false;
        return selector_matches(cs, *e, st ? *st : static_cast<const ElementStateProvider&>(null_state));
    }
    // Counts how many elements in the document a selector matches.
    int count(std::string_view sel, const ElementStateProvider* st = nullptr) {
        CompiledSelector cs;
        SelectorParseError pe;
        if (!parse_selector(sel, &cs, &pe)) return -1;
        int n = 0;
        walk(doc.get(), cs, st ? *st : static_cast<const ElementStateProvider&>(null_state), &n);
        return n;
    }
    void walk(Node* node, const CompiledSelector& cs, const ElementStateProvider& st, int* n) {
        for (const auto& c : node->children()) {
            if (c->is_element() && selector_matches(cs, *static_cast<Element*>(c.get()), st)) ++(*n);
            walk(c.get(), cs, st, n);
        }
    }
};

} // namespace

void test_selector_match() {
    M m;
    CHECK(m.load(
        "<div id=root class='page wide'>"
        "  <h1 id=title>T</h1>"
        "  <p id=p1 class='lead'>a</p>"
        "  <p id=p2 class='lead hot' data-k='x-y' lang='en-GB'>b</p>"
        "  <ul id=list><li id=l1>1</li><li id=l2 class=sel>2</li><li id=l3>3</li></ul>"
        "  <a id=link href='#x'>go</a>"
        "  <span id=empty></span>"
        "</div>"));

    // ---- simple selectors
    CHECK(m.match("div", m.id("root")));
    CHECK(m.match("#root", m.id("root")));
    CHECK(m.match(".page", m.id("root")));
    CHECK(m.match(".wide", m.id("root")));      // second token in the class list
    CHECK(!m.match(".pag", m.id("root")));      // must not prefix-match
    CHECK(m.match("*", m.id("root")));
    CHECK(!m.match("span", m.id("root")));

    // ---- combinators
    CHECK(m.match("div > h1", m.id("title")));
    CHECK(m.match("div h1", m.id("title")));
    CHECK(!m.match("ul > li > p", m.id("p1")));
    CHECK(m.match("#p1 + #p2", m.id("p2")));
    CHECK(!m.match("#title + #p2", m.id("p2")));   // adjacent means immediately
    CHECK(m.match("#title ~ #p2", m.id("p2")));    // general sibling spans
    CHECK(m.match("body div > ul li", m.id("l2")));

    // ---- structural pseudo-classes
    CHECK(m.match(":first-child", m.id("l1")));
    CHECK(m.match(":last-child", m.id("l3")));
    CHECK(!m.match(":first-child", m.id("l2")));
    CHECK(m.match(":only-child", m.id("title")) == false);   // has siblings
    CHECK(m.match("li:nth-child(2)", m.id("l2")));
    CHECK(m.match("li:nth-child(odd)", m.id("l1")));
    CHECK(m.match("li:nth-child(odd)", m.id("l3")));
    CHECK(!m.match("li:nth-child(odd)", m.id("l2")));
    CHECK(m.match("li:nth-last-child(1)", m.id("l3")));
    CHECK(m.match("p:first-of-type", m.id("p1")));
    CHECK(m.match("p:last-of-type", m.id("p2")));
    CHECK(m.match("p:nth-of-type(2)", m.id("p2")));
    CHECK(m.match(":empty", m.id("empty")));
    CHECK(!m.match(":empty", m.id("title")));      // has a text child

    // ---- :root is the element whose parent is the Document
    CHECK(m.count(":root") == 1);
    CHECK(m.match(":root", static_cast<Element*>(m.doc->children()[0].get())));

    // ---- attribute selectors
    CHECK(m.match("[data-k]", m.id("p2")));
    CHECK(m.match("[data-k=x-y]", m.id("p2")));
    CHECK(!m.match("[data-k=X-Y]", m.id("p2")));       // ordinal by default
    CHECK(m.match("[data-k=X-Y i]", m.id("p2")));      // ...unless flagged
    CHECK(m.match("[data-k^=x]", m.id("p2")));
    CHECK(m.match("[data-k$=y]", m.id("p2")));
    CHECK(m.match("[data-k*=-]", m.id("p2")));
    CHECK(m.match("[class~=hot]", m.id("p2")));
    CHECK(!m.match("[class~=ho]", m.id("p2")));
    CHECK(m.match("[lang|=en]", m.id("p2")));          // en-GB matches en
    CHECK(!m.match("[lang|=e]", m.id("p2")));          // but not a partial subtag

    // ---- :not / :is / :where
    CHECK(m.match("p:not(.hot)", m.id("p1")));
    CHECK(!m.match("p:not(.hot)", m.id("p2")));
    CHECK(m.match(":is(h1, p)", m.id("title")));
    CHECK(m.match(":where(h1, p)", m.id("p1")));
    CHECK(m.match("p:not(.hot, .nope)", m.id("p1")));
    CHECK(!m.match("p:not(.lead)", m.id("p1")));       // :not with a list is AND-of-nones

    // ---- :has, including the relative-selector anchor
    CHECK(m.match("ul:has(> li)", m.id("list")));
    CHECK(m.match("ul:has(.sel)", m.id("list")));
    CHECK(!m.match("ul:has(> p)", m.id("list")));
    CHECK(m.match("#title:has(+ p)", m.id("title")));
    CHECK(m.match("#title:has(~ #link)", m.id("title")));
    CHECK(!m.match("#l3:has(+ li)", m.id("l3")));      // nothing after l3
    // :has must not escape upward: #l1 has no ancestor search
    CHECK(!m.match("#l1:has(ul)", m.id("l1")));

    // ---- :lang walks up to the nearest lang attribute
    CHECK(m.match(":lang(en)", m.id("p2")));
    CHECK(m.match(":lang(en-GB)", m.id("p2")));
    CHECK(!m.match(":lang(fr)", m.id("p2")));

    // ---- links
    CHECK(m.match("a:any-link", m.id("link")));
    CHECK(m.match("a:link", m.id("link")));
    CHECK(!m.match("a:visited", m.id("link")));        // no history in a headless host

    // ---- interaction state comes from the provider
    {
        FakeState st;
        st.hovered = m.id("p2");
        CHECK(m.match(":hover", m.id("p2"), &st));
        CHECK(!m.match(":hover", m.id("p1"), &st));
        CHECK(m.match("p.lead:hover", m.id("p2"), &st));
        CHECK(m.count(":hover", &st) == 1);
        // Only disableable form elements match :enabled, never ordinary text.
        CHECK(!m.match(":enabled", m.id("p1"), &st));
    }

    // ---- a selector ending in a pseudo-element never matches the element
    CHECK(!m.match("div::before", m.id("root")));
    CHECK(!m.match("::before", m.id("root")));

    // ---- counts across the document
    CHECK(m.count("li") == 3);
    CHECK(m.count("p.lead") == 2);
    CHECK(m.count("li:nth-child(odd)") == 2);
    CHECK(m.count("[href]") == 1);
}

// A combinator that can reach several elements has to try each of them: the
// nearest match for one compound need not carry the rest of the selector.
void test_selector_backtracking() {
    M m;
    CHECK(m.load(
        "<div class=a><div class=b><div class=b><span class=c id=nested>x</span></div></div></div>"
        "<div class=b><div class=b><span class=c id=outside>x</span></div></div>"
        "<div><p class=x>1</p><p class=y>2</p><p class=y>3</p><p class=z id=z>4</p></div>"
        "<div><p class=x>1</p><p>-</p><p class=y>2</p><p class=z id=gap>3</p></div>"
        "<div class=r><div><i class=s></i><div class=q><div><u class=t id=deep>x</u></div></div></div></div>"
        "<div class=r><i class=s></i><div><div class=q><div class=q><u class=t id=mixed>x</u></div></div></div></div>"));
    CHECK(m.match(".a > .b .c", m.id("nested")));
    CHECK(!m.match(".a > .b .c", m.id("outside")));
    CHECK(m.match(".x + .y ~ .z", m.id("z")));
    CHECK(!m.match(".x + .y ~ .z", m.id("gap")));
    CHECK(m.match(".x ~ .y ~ .z", m.id("gap")));
    // Siblings of an ancestor, tried again for each ancestor.
    CHECK(m.match(".r .s ~ .q .t", m.id("deep")));
    CHECK(m.match(".r > .s ~ div .t", m.id("mixed")));
    CHECK(!m.match(".r > .s ~ .q .t", m.id("mixed")));
    CHECK(m.match(".r > .s + div > .q .t", m.id("mixed")));
    CHECK(m.match("div:not(.a > .b .b) .c", m.id("nested")));

    // Trying every combination of ancestors would take longer than the test.
    std::string deep = "<div id=top>";
    for (int i = 0; i < 200; ++i) deep += "<div class=n>";
    deep += "<b id=leaf></b>";
    CHECK(m.load(deep));
    std::string selector = ".absent";
    for (int i = 0; i < 30; ++i) selector += " .n";
    CHECK(!m.match(selector + " #leaf", m.id("leaf")));
    CHECK(m.match("#top" + selector.substr(7) + " #leaf", m.id("leaf")));
}

// `.on ~ .row` on a long list: every step back used to count the list from its
// start, 800 million child visits here where 40,000 are enough.
void test_selector_sibling_walk_is_linear() {
    M m;
    std::string rows = "<ul>";
    for (int i = 0; i < 40000; ++i) rows += "<li class=row></li>";
    CHECK(m.load(rows + "<li class=row id=last></li></ul>"));
    const auto start = std::chrono::steady_clock::now();
    CHECK(!m.match(".on ~ .row", m.id("last")));
    CHECK(!m.match(".on + .row ~ .row", m.id("last")));
    CHECK(!m.match("li:has(~ .on)", static_cast<Element*>(m.id("last")->parent()->children()[0].get())));
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500));
}

// Escaped punctuation and digits in names, as utility classes are written.
// The counts are Chrome's querySelectorAll.
void test_selector_escapes() {
    M m;
    CHECK(m.load("<p class='md:flex w-1/2 2xl:p-[1.5] a.b' id='1:x' data-n='a\nb' title='q\"q'>x</p><x-y>t</x-y>"));
    const std::pair<const char*, int> cases[] = {
        {R"(.md\:flex)", 1}, {R"(.w-1\/2)", 1}, {R"(.\32xl\:p-\[1\.5\])", 1}, {R"(.\32 xl\:p-\[1\.5\])", 1},
        {R"(.a\.b)", 1}, {R"(.a\.b.md\:flex)", 1}, {R"(#\31\:x)", 1}, {R"(#\31 \:x)", 1},
        {R"(p:not(.md\:flex))", 0}, {R"(p:not(.md\:hidden))", 1}, {R"(p:is(.md\:flex,.z))", 1},
        {R"([data-n="a\a b"])", 1}, {R"([title="q\"q"])", 1}, {R"([title=q\"q])", 1}, {R"(\70)", 1},
        {R"(\70.md\:flex)", 1}, {R"(.md\:flex + x-y)", 1}, {".md\\\nflex", -1},
    };
    for (const auto& [selector, expected] : cases) {
        const int got = m.count(selector);
        CHECK_EQ(std::string(selector) + " " + std::to_string(got),
                 std::string(selector) + " " + std::to_string(expected));
        if (expected < 0) continue;
        // The same through a stylesheet, which writes the text out again, and
        // through a component's scope, which takes it apart.
        Stylesheet sheet;
        CssParseError err;
        CHECK(parse_stylesheet(std::string(selector) + "{}", true, &sheet, &err));
        const std::string& text = static_cast<const StyleRule&>(*sheet.rules[0]).selectors[0];
        CHECK(m.count(text) == expected);
        for (const Ref<Node>& c : m.doc->get_element_by_id("1:x")->parent()->children())
            static_cast<Element&>(*c).set_attribute(kComponentScopeAttribute, "card");
        const std::vector<std::string> scoped = scope_selector_list(text, "card");
        CHECK(scoped.size() == 1 && m.count(scoped[0]) == expected);
    }
}
