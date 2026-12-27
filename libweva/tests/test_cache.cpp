#include "check.h"
#include "weva/cascade.h"
#include "weva/dom.h"
#include "weva/html.h"
#include <memory>
#include <string>

using namespace weva;

namespace {
struct C {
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
    std::string colour(std::string_view element_id) {
        ComputedStyle cs;
        engine.compute(*id(element_id), state, nullptr, &cs);
        return std::string(cs.get("color"));
    }
};
} // namespace

void test_match_cache() {
    // ---- identical siblings share a cache entry
    {
        C c;
        CHECK(c.html("<div id=x class=k>1</div><div id=y class=k>2</div>"
                     "<div class=k>3</div><div class=k>4</div>"));
        CHECK(c.css(".k { color: red }"));
        c.engine.reset_cache_stats();
        for (auto* el : c.doc->get_elements_by_tag_name("div")) {
            c.engine.collect_matches(*el, c.state);
        }
        // Unreferenced action IDs do not change stylesheet matches.
        CHECK(c.engine.cache_stats().hits == 3);
        CHECK(c.engine.cache_stats().skipped == 0);
    }

    // The same applies to IDs on ancestors, but nested selectors, a later
    // stylesheet, and ID mutation must still distinguish observed values.
    {
        C c;
        CHECK(c.html("<section id=one><div id=a></div></section><section id=two><div id=b></div></section>"));
        CHECK(c.css("div { color: red }"));
        CHECK(c.colour("a") == "red");
        c.engine.reset_cache_stats();
        CHECK(c.colour("b") == "red");
        CHECK(c.engine.cache_stats().hits == 1);
        CHECK(c.css(":is(#one) > div:not(#b) { color: blue }"));
        CHECK(c.colour("a") == "blue");
        CHECK(c.colour("b") == "red");
        c.id("one")->set_attribute("id", "other");
        CHECK(c.colour("a") == "red");
        CHECK(c.css("[id^=oth] > div { color: lime }"));
        CHECK(c.colour("a") == "lime");
        CHECK(c.colour("b") == "red");
    }
    {
        C c;
        CHECK(c.html("<div></div><div id=''></div><div id=x></div>"));
        CHECK(c.css("div { color: red } [id] { color: blue } [id=x] { color: lime }"));
        const auto elements = c.doc->get_elements_by_tag_name("div");
        const char* colors[] = {"red", "blue", "lime"};
        for (size_t i = 0; i < elements.size(); ++i) {
            ComputedStyle style;
            c.engine.compute(*elements[i], c.state, nullptr, &style);
            CHECK(style.get("color") == colors[i]);
        }
    }

    // Exact metadata predicates only distinguish mentioned values. This
    // includes predicates on ancestors, empty values and presence checks.
    {
        C c;
        CHECK(c.html("<section data-key=row-a><div id=a data-mode=one></div></section>"
                     "<section data-key=row-b><div id=b data-mode=two></div></section>"
                     "<section data-key=''><div id=z></div></section>"));
        CHECK(c.css("div{color:red} [data-key=selected] div{color:blue}"
                    "[data-mode]{width:7px} [data-key=''] div{color:lime}"));
        CHECK(c.colour("a") == "red");
        c.engine.reset_cache_stats();
        CHECK(c.colour("b") == "red");
        CHECK(c.engine.cache_stats().hits == 1);
        CHECK(c.colour("z") == "lime");
        auto* parent = static_cast<Element*>(c.id("b")->parent());
        parent->set_attribute("data-key", "selected");
        CHECK(c.colour("b") == "blue");
        parent->set_attribute("data-key", "row-b");
        CHECK(c.colour("b") == "red");
        CHECK(c.css("[data-key$='b'] div{color:yellow} [data-mode=ONE i]{color:purple}"));
        CHECK(c.colour("a") == "purple");
        CHECK(c.colour("b") == "yellow");
        ComputedStyle absent;
        c.engine.compute(*c.id("z"), c.state, nullptr, &absent);
        CHECK(absent.get("width") != "7px");
    }

    // A positional rule for a caption must not scan sibling lists or split
    // cache entries for unrelated controls. The matching subject still folds
    // its rank/content and remains correct after mutation.
    {
        C c;
        CHECK(c.html("<main><button id=a>A</button><button id=b>B</button>"
                     "<figcaption id=empty></figcaption><figcaption id=full>text</figcaption></main>"));
        CHECK(c.css("button,figcaption{color:red} figcaption:empty{color:blue}"));
        CHECK(c.colour("a") == "red");
        c.engine.reset_cache_stats();
        CHECK(c.colour("b") == "red");
        CHECK(c.engine.cache_stats().hits == 1);
        CHECK(c.colour("empty") == "blue");
        CHECK(c.colour("full") == "red");
        CHECK(c.css("button:is(:first-child){color:lime}"));
        CHECK(c.colour("a") == "lime");
        CHECK(c.colour("b") == "red");
    }

    // Attribute order may commute; the association between a name and its
    // value must not. Swapping booleans used to hide an open tool by sharing
    // the closed tool's stylesheet matches. Ancestor keys need the same rule.
    {
        C c;
        CHECK(c.html("<section id=a data-open=false data-movable=true><div id=x></div></section>"
                     "<section id=b data-open=true data-movable=false><div id=y></div></section>"));
        CHECK(c.css("section,div{color:red} [data-open=true]{color:blue}"
                    "[data-movable=true] > div{color:lime}"));
        CHECK(c.colour("a") == "red");
        CHECK(c.colour("b") == "blue");
        CHECK(c.colour("x") == "lime");
        CHECK(c.colour("y") == "red");
        c.id("b")->set_attribute("data-open", "false");
        c.id("b")->set_attribute("data-movable", "true");
        CHECK(c.colour("b") == "red");
        CHECK(c.colour("y") == "lime");
    }

    // ---- a cached result must equal the uncached one
    {
        C c;
        CHECK(c.html("<div class=k>1</div><div class=k>2</div>"));
        CHECK(c.css(".k { color: red } div { color: blue }"));
        auto els = c.doc->get_elements_by_tag_name("div");
        auto first = c.engine.collect_matches(*els[0], c.state);
        auto second = c.engine.collect_matches(*els[1], c.state);
        CHECK(first.size() == second.size());
        for (std::size_t i = 0; i < first.size(); ++i) {
            CHECK(first[i].declaration->value_text == second[i].declaration->value_text);
        }
    }

    // ---- THE zebra-striping bug: :nth-child must not share across siblings.
    // Without folding sibling index into the key, every row gets row 1's
    // match set and the striping paints uniformly.
    {
        C c;
        CHECK(c.html("<ul><li id=r1>1</li><li id=r2>2</li><li id=r3>3</li></ul>"));
        CHECK(c.css("li { color: white } li:nth-child(odd) { color: grey }"));
        CHECK(c.colour("r1") == "grey");
        CHECK(c.colour("r2") == "white");
        CHECK(c.colour("r3") == "grey");
    }

    // ---- :first-child / :last-child likewise
    {
        C c;
        CHECK(c.html("<ul><li id=a>1</li><li id=b>2</li><li id=d>3</li></ul>"));
        CHECK(c.css("li { color: white } li:first-child { color: red } li:last-child { color: blue }"));
        CHECK(c.colour("a") == "red");
        CHECK(c.colour("b") == "white");
        CHECK(c.colour("d") == "blue");
    }

    // ---- sibling combinators disable sharing for their possible subjects:
    // composition cannot be represented in a per-element key.
    {
        C c;
        CHECK(c.html("<div><p id=p1>1</p><p id=p2>2</p><span id=s>s</span><p id=p3>3</p></div>"));
        CHECK(c.css("p { color: white } p + p { color: red } span { color: blue }"));
        CHECK(c.colour("p1") == "white");
        CHECK(c.colour("p2") == "red");
        CHECK(c.colour("p3") == "white");   // preceded by <span>, not <p>
        CHECK(c.engine.cache_stats().hits == 0);
        CHECK(c.engine.cache_stats().skipped > 0);
        CHECK(c.colour("s") == "blue");
        c.engine.reset_cache_stats();
        CHECK(c.colour("s") == "blue");
        CHECK(c.engine.cache_stats().hits == 1);
        CHECK(c.engine.cache_stats().skipped == 0);
    }

    // ---- of-type pseudos also disable sharing
    {
        C c;
        CHECK(c.html("<div><span>s</span><p id=q1>1</p><p id=q2>2</p></div>"));
        CHECK(c.css("p { color: white } p:first-of-type { color: red }"));
        CHECK(c.colour("q1") == "red");
        CHECK(c.colour("q2") == "white");
    }

    // ---- :has() disables sharing: it depends on descendants the key cannot see
    {
        C c;
        CHECK(c.html("<div id=h1><b>x</b></div><div id=h2>y</div>"));
        CHECK(c.css("div { color: white } div:has(b) { color: red }"));
        CHECK(c.colour("h1") == "red");
        CHECK(c.colour("h2") == "white");
        CHECK(c.engine.cache_stats().skipped > 0);
    }

    // A keyed :has subject must not disable unrelated match-cache entries.
    for (const char* selector : {"form:has(.bad)", ".panel:has(.bad)", "#f:has(.bad)"}) {
        C c;
        CHECK(c.html("<form id=f class=panel><input id=a><input id=b></form>"));
        CHECK(c.css(std::string("form,input{color:white}") + selector + "{color:red}"));
        CHECK(c.colour("a") == "white");
        c.engine.reset_cache_stats();
        CHECK(c.colour("a") == "white");
        CHECK(c.engine.cache_stats().hits == 1);
        CHECK(c.engine.cache_stats().skipped == 0);
        CHECK(c.colour("f") == "white");
        c.id("b")->set_attribute("class", "bad");
        CHECK(c.colour("f") == "red");
        CHECK(c.colour("a") == "white");
        c.id("b")->remove_attribute("class");
        CHECK(c.colour("f") == "white");
    }
    // A :has on an ancestor affects the rightmost subject, not its own tag.
    {
        C c;
        CHECK(c.html("<form id=f><input id=a><input id=b></form>"));
        CHECK(c.css("input{color:white}form:has(.bad) input{color:red}"));
        CHECK(c.colour("a") == "white");
        c.id("b")->set_attribute("class", "bad");
        CHECK(c.colour("a") == "red");
        c.id("b")->remove_attribute("class");
        CHECK(c.colour("a") == "white");
    }
    // Nested/unkeyed subjects remain conservative, including negative matching.
    for (const char* selector : {":is(form:has(.bad),input)", ":not(:has(.bad))"}) {
        C c;
        CHECK(c.html("<form id=f><input id=a></form>"));
        CHECK(c.css(std::string(selector) + "{color:red}"));
        c.engine.collect_matches(*c.id("a"), c.state);
        c.engine.reset_cache_stats();
        c.engine.collect_matches(*c.id("a"), c.state);
        CHECK(c.engine.cache_stats().skipped == 1);
    }

    // Inline values and binding metadata do not change stylesheet matches.
    // Their own declarations are still applied independently after the hit.
    {
        C c;
        CHECK(c.html("<section style='left:1px' data-key=a title=A><div class=k>a</div></section>"
                     "<section style='left:2px' data-key=b title=B><div class=k style='color: lime' data-each=Items on-click=Pick>b</div></section>"));
        CHECK(c.css(".k { color: red }"));
        auto els = c.doc->get_elements_by_tag_name("div");
        c.engine.reset_cache_stats();
        c.engine.collect_matches(*els[0], c.state);
        c.engine.collect_matches(*els[1], c.state);
        CHECK(c.engine.cache_stats().skipped == 0);
        CHECK(c.engine.cache_stats().hits == 1);
        ComputedStyle plain, inline_style;
        c.engine.compute(*els[0], c.state, nullptr, &plain);
        c.engine.compute(*els[1], c.state, nullptr, &inline_style);
        CHECK(plain.get("color") == "red" && inline_style.get("color") == "lime");

        // A later stylesheet can start observing an ignored attribute, even
        // inside functional selectors and on ancestors. Old matches retire.
        CHECK(c.css(":is([data-key=b], [title=A]) > div { background-color: blue }"
                    "section[style='left:2px'] > div { border-top-width: 9px }"
                    "div:not([data-each=Items]) { width: 7px }"
                    "[on-click=Pick] { height: 11px }"));
        c.engine.compute(*els[0], c.state, nullptr, &plain);
        c.engine.compute(*els[1], c.state, nullptr, &inline_style);
        CHECK(plain.get("background-color") == "blue" && inline_style.get("background-color") == "blue");
        CHECK(plain.get("border-top-width") != "9px" && inline_style.get("border-top-width") == "9px");
        CHECK(plain.get("width") == "7px" && inline_style.get("width") != "7px");
        CHECK(plain.get("height") != "11px" && inline_style.get("height") == "11px");
        els[1]->set_attribute("data-each", "Other");
        c.engine.compute(*els[1], c.state, nullptr, &inline_style);
        CHECK(inline_style.get("width") == "7px");
    }

    // ---- an ANCESTOR's class changes the key even when the ancestor's own
    // match set does not. `.parent #c` matches only the descendant.
    {
        C c;
        CHECK(c.html("<div class=parent><span id=c1>x</span></div>"
                     "<div class=other><span id=c2>x</span></div>"));
        CHECK(c.css("span { color: white } .parent span { color: red }"));
        CHECK(c.colour("c1") == "red");
        CHECK(c.colour("c2") == "white");
    }

    // ---- attribute VALUES are part of the key, not just names
    {
        C c;
        CHECK(c.html("<div id=o data-state=open>a</div><div id=k data-state=closed>b</div>"));
        CHECK(c.css("div { color: white } [data-state=open] { color: red }"));
        CHECK(c.colour("o") == "red");
        CHECK(c.colour("k") == "white");
    }

    // ---- class token ORDER must not change the key
    {
        C c;
        CHECK(c.html("<div class='a b'>1</div><div class='b a'>2</div>"));
        CHECK(c.css(".a.b { color: red }"));
        auto els = c.doc->get_elements_by_tag_name("div");
        c.engine.reset_cache_stats();
        c.engine.collect_matches(*els[0], c.state);
        c.engine.collect_matches(*els[1], c.state);
        CHECK(c.engine.cache_stats().hits == 1);   // shared despite the reordering
    }
}

// The key stands for everything a rule can read. Two elements with one key
// and different matches show the wrong style, and nothing reports it.
void test_match_cache_keys() {
    // A sibling combinator can sit left of an ANCESTOR of the subject.
    {
        C c;
        CHECK(c.html("<div><i id=t1 class='tab active'></i><div class=panel><b class=title id=a>A</b></div></div>"
                     "<div><i id=t2 class=tab></i><div class=panel><b class=title id=b>B</b></div></div>"
                     "<div><i></i><div class=panel><b class=title id=n>N</b></div></div>"));
        CHECK(c.css("b { color: white } .tab.active ~ .panel .title { color: red }"));
        CHECK_EQ(c.colour("a"), "red");
        CHECK_EQ(c.colour("b"), "white");
        c.id("t1")->set_attribute("class", "tab");
        c.id("t2")->set_attribute("class", "tab active");
        CHECK_EQ(c.colour("a"), "white");
        CHECK_EQ(c.colour("b"), "red");
        // No sibling anywhere up the tree carries one of the classes: cached.
        CHECK_EQ(c.colour("n"), "white");
        c.engine.reset_cache_stats();
        CHECK_EQ(c.colour("n"), "white");
        CHECK(c.engine.cache_stats().hits == 1);
    }

    // A tag spelled like the class must not cancel it out of the key.
    {
        C c;
        CHECK(c.html("<header class=header><a id=h>x</a></header><footer class=footer><a id=f>x</a></footer>"
                     "<nav class=menu><a id=n>x</a></nav><menu class=nav><a id=m>x</a></menu>"));
        CHECK(c.css(".header a { color: red } .footer a { color: blue } .menu a { color: lime } .nav a { color: teal }"));
        CHECK_EQ(c.colour("h"), "red");
        CHECK_EQ(c.colour("f"), "blue");
        CHECK_EQ(c.colour("n"), "lime");
        CHECK_EQ(c.colour("m"), "teal");
    }

    // [class...] reads the attribute as written, on the element and above it.
    {
        C c;
        CHECK(c.html("<p id=a class='icon-home big'><b id=a1>x</b></p><p id=b class='big icon-home'><b id=b1>x</b></p>"
                     "<i id=none>x</i><i id=empty class=''>x</i>"));
        CHECK(c.css("p,b,i { color: white } [class^='icon-'] { color: red } [class='big icon-home'] b { color: blue }"
                    "i[class] { color: lime }"));
        CHECK_EQ(c.colour("a"), "red");
        CHECK_EQ(c.colour("b"), "white");
        CHECK_EQ(c.colour("a1"), "white");
        CHECK_EQ(c.colour("b1"), "blue");
        CHECK_EQ(c.colour("none"), "white");
        CHECK_EQ(c.colour("empty"), "lime");
    }

    // Pseudo-classes read attributes no selector names.
    {
        C c;
        CHECK(c.html("<a id=a href=x>x</a><a id=b>x</a><p lang=en><b id=en>x</b></p><p lang=fr><b id=fr>x</b></p>"
                     "<p dir=rtl><b id=rtl>x</b></p><p dir=ltr><b id=ltr>x</b></p>"
                     "<input id=r required><input id=o><input id=ro readonly><input id=ck type=checkbox>"
                     "<div id=ce contenteditable>x</div><div id=nce>x</div>"));
        CHECK(c.css(":any-link { color: red } b:lang(en) { color: lime } b:dir(rtl) { color: teal }"
                    "input:required { color: blue } input:read-only { color: gray } div:read-write { color: gold }"));
        CHECK_EQ(c.colour("a"), "red");
        CHECK(c.colour("b") != "red");
        CHECK_EQ(c.colour("en"), "lime");
        CHECK(c.colour("fr") != "lime");
        CHECK_EQ(c.colour("rtl"), "teal");
        CHECK(c.colour("ltr") != "teal");
        CHECK_EQ(c.colour("r"), "blue");
        CHECK(c.colour("o") != "blue" && c.colour("o") != "gray");
        CHECK_EQ(c.colour("ro"), "gray");
        CHECK_EQ(c.colour("ck"), "gray");
        CHECK_EQ(c.colour("ce"), "gold");
        CHECK(c.colour("nce") != "gold");
    }
}

// A value a script writes every frame must not leave a match list behind for
// each number it passes through.
void test_match_cache_is_bounded() {
    C c;
    CHECK(c.html("<div id=bar class=bar aria-valuenow=0><b id=label>x</b></div>"));
    CHECK(c.css(".bar { color: white } .bar b { color: red }"));
    CHECK_EQ(c.colour("label"), "red");
    c.engine.reset_cache_stats();
    for (int i = 0; i < 10000; ++i) {
        c.id("bar")->set_attribute("aria-valuenow", std::to_string(i) + ".25");
        c.colour("bar");
        c.colour("label");
    }
    // No selector reads the attribute, so its value changes no match.
    CHECK(c.engine.cache_stats().misses <= 1);
    CHECK(c.engine.cached_match_lists() < 8);

    // Read by a selector, every value is its own entry; the cache is not.
    CHECK(c.css("[aria-valuenow^='99'] b { color: blue }"));
    for (int i = 0; i < 20000; ++i) {
        c.id("bar")->set_attribute("aria-valuenow", std::to_string(i) + ".25");
        c.colour("label");
    }
    CHECK(c.engine.cached_match_lists() <= 8192);
    c.id("bar")->set_attribute("aria-valuenow", "99");
    CHECK_EQ(c.colour("label"), "blue");
    c.id("bar")->set_attribute("aria-valuenow", "10");
    CHECK_EQ(c.colour("label"), "red");
}
