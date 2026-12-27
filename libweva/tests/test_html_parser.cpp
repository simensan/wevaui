#include "check.h"
#include "weva/dom.h"
#include "weva/html.h"
#include <string>
#include <utility>

using namespace weva;

namespace {

struct P {
    SymbolTable symbols;
    HtmlParseError error;
    Ref<Document> doc;

    bool run(std::string_view src, bool strict = true, std::vector<HtmlParseError>* reported = nullptr) {
        ParseOptions o;
        o.strict = strict;
        o.diagnostics = reported;
        doc = parse_html(src, &symbols, o, &error);
        return static_cast<bool>(doc);
    }
};

// "div>span#x.cls" style shape dump, so structural expectations read at a glance.
std::string shape(Node* n) {
    std::string out;
    for (const auto& c : n->children()) {
        if (c->is_element()) {
            auto* e = static_cast<Element*>(c.get());
            out += e->tag_name();
            if (!e->id().empty()) out += "#" + std::string(e->id());
            if (!c->children().empty()) out += "(" + shape(c.get()) + ")";
        } else {
            out += "'" + static_cast<TextNode*>(c.get())->data() + "'";
        }
        out += " ";
    }
    if (!out.empty()) out.pop_back();
    return out;
}

} // namespace

void test_html_parser() {
    // ---- a bare fragment gets the full browser shape: html > head + body.
    //
    // The empty <head> is load-bearing for structural selectors: without it
    // <body> is :nth-child(1) rather than :nth-child(2). Fixed in both engines
    // (HtmlParser.cs EnsureBody now calls EnsureHead).
    {
        P p;
        CHECK(p.run("<main class=\"hud\">hi</main>"));
        CHECK(shape(p.doc.get()) == "html(head body(main('hi')))");
    }

    // ---- the empty <head> exists so <body> is the SECOND child. This is the
    // whole reason for the fix; a shape assertion alone would not catch a
    // regression that emitted <head> after <body>.
    {
        P p;
        CHECK(p.run("<div>x</div>"));
        auto* html = static_cast<Element*>(p.doc->children()[0].get());
        CHECK(html->tag_name() == "html");
        CHECK(html->children().size() == 2);
        CHECK(static_cast<Element*>(html->children()[0].get())->tag_name() == "head");
        CHECK(static_cast<Element*>(html->children()[1].get())->tag_name() == "body");
    }

    // ---- head content still routes correctly now that head is unconditional
    {
        P p;
        CHECK(p.run("<link rel=stylesheet href=a.css><div>x</div>"));
        CHECK(shape(p.doc.get()) == "html(head(link) body(div('x')))");
    }

    // ---- an explicit <html> is trusted verbatim, no synthesis
    {
        P p;
        CHECK(p.run("<html><body><div>x</div></body></html>"));
        CHECK(shape(p.doc.get()) == "html(body(div('x')))");
    }

    // ---- empty / whitespace / doctype-only keep the zero-element contract
    {
        P p;
        CHECK(p.run(""));
        CHECK(p.doc->children().empty());
        // Whitespace-only skips fragment synthesis (no wrappers), but the
        // text token still reaches BuildTree and becomes a child of Document.
        // "empty Document" in the C# comment means no element wrappers.
        P p2;
        CHECK(p2.run("   \n\t "));
        CHECK(p2.doc->children().size() == 1);
        CHECK(!p2.doc->children()[0]->is_element());
        P p3;
        CHECK(p3.run("<!DOCTYPE html>"));
        CHECK(p3.doc->children().empty());
    }

    // ---- head-content routing, and the <style> text bug this guards against:
    // text inside an open style must not close <head> mid-element.
    {
        P p;
        CHECK(p.run("<style>.a{color:red}</style><div>content</div>"));
        CHECK(shape(p.doc.get()) == "html(head(style('.a{color:red}')) body(div('content')))");
    }

    // ---- <template> is body content, not head (Weva binding blocks)
    {
        P p;
        CHECK(p.run("<template>x</template>"));
        CHECK(shape(p.doc.get()) == "html(head body(template('x')))");
    }

    // ---- implicit close: <p>One<p>Two are siblings, not nested
    {
        P p;
        CHECK(p.run("<p>One<p>Two"));
        CHECK(shape(p.doc.get()) == "html(head body(p('One') p('Two')))");
    }

    // ---- void elements never open a scope
    {
        P p;
        CHECK(p.run("<div><br><img src=a.png>after</div>"));
        CHECK(shape(p.doc.get()) == "html(head body(div(br img 'after')))");
    }

    // ---- <li> closes on <li>; the <ul> scope is not crossed
    {
        P p;
        CHECK(p.run("<ul><li>a<li>b</ul>"));
        CHECK(shape(p.doc.get()) == "html(head body(ul(li('a') li('b'))))");
    }

    // ---- optional-close scope guard. Without it the </li> is mis-attributed
    // to the outer <li> and the pop loop raises a fatal mismatch.
    {
        P p;
        CHECK(p.run("<ul><li><ul><span></span></li></ul></ul>"));
        CHECK(p.error.message.empty());
    }

    // ---- adoption agency. The <p> is closed, the <a> is popped onto the
    // active-formatting list and reconstructed inside the <div>, and the
    // trailing </p> finds no match (body and html are both optional-close, so
    // the scope search runs off the stack) and inserts an empty <p>.
    //
    // NOTE: this is NOT Chrome's DOM. Chrome produces
    //   <p>Click <a></a></p> <a><div>here</div></a> <a> to start</a> <p></p>
    // i.e. the <a> wraps the <div> and also wraps the trailing text. The C#
    // AAA-lite instead nests <a> *inside* the <div> and leaves " to start"
    // unwrapped, because </a> clears the AFL before the text arrives. The C#
    // comment claims Chrome parity; the algorithm as written does not deliver
    // it. Reproduced faithfully — fixing it here would register as oracle
    // divergence. Flagged in PORT_PLAN.md.
    {
        P p;
        CHECK(p.run("<p>Click <a href=\"#\"><div>here</div></a> to start</p>"));
        CHECK(shape(p.doc.get()) ==
              "html(head body(p('Click ' a) div(a('here')) ' to start' p))");
    }

    // ---- a reconstructed formatting element clones its attributes
    {
        P p;
        CHECK(p.run("<p><b class=\"hl\"><div>x</div></b>tail</p>"));
        auto bolds = p.doc->get_elements_by_class_name("hl");
        CHECK(bolds.size() == 2);            // the original, plus the clone in <div>
        for (auto* b : bolds) CHECK(b->get_attribute("class") == "hl");
    }

    // ---- strict mode reports, never throws
    {
        P p;
        CHECK(!p.run("<div><span></div>"));
        CHECK(p.error.message.find("Mismatched end tag") != std::string::npos);

        P p2;
        CHECK(!p2.run("<div>"));
        CHECK(p2.error.message == "Unclosed element 'div'");

        P p3;
        CHECK(!p3.run("</br>"));
        CHECK(p3.error.message.find("void element") != std::string::npos);
    }

    // ---- lenient mode absorbs the same input
    {
        P p;
        CHECK(p.run("<div><span></div>", /*strict=*/false));
        CHECK(p.run("<div>", /*strict=*/false));
    }

    // ---- attributes reach the DOM, ids are queryable
    for (const char* tag : {"script", "style", "textarea", "title", "xmp", "iframe", "noembed", "noframes"}) {
        P p;
        const std::string text = "<link id=fake rel=stylesheet href=fake.css><2</" +
            std::string(tag) + "-other>&amp;";
        CHECK(p.run("<" + std::string(tag) + " id=source>" + text + "</" + tag +
            "><div id=after></div>"));
        CHECK(p.doc->get_element_by_id("fake") == nullptr);
        CHECK(p.doc->get_element_by_id("after") != nullptr);
        const auto* source = p.doc->get_element_by_id("source");
        CHECK(source != nullptr);
        CHECK(source->children().size() == 1);
        const bool decode = std::string_view(tag) == "textarea" || std::string_view(tag) == "title";
        const std::string expected = decode ? text.substr(0, text.size() - 5) + "&" : text;
        CHECK(static_cast<TextNode*>(source->children().front().get())->data() == expected);
    }
    {
        P p;
        CHECK(p.run("<textarea id=f>\n\n&lt;b&gt;</TEXTAREA ><div id=after></div>"));
        CHECK(static_cast<TextNode*>(p.doc->get_element_by_id("f")->children().front().get())->data() == "\n<b>");
        CHECK(p.doc->get_element_by_id("after") != nullptr);
    }
    {
        // Chrome keeps the first occurrence, including an empty value. Attribute
        // names are ASCII case-insensitive; a later spelling cannot replace it.
        P p;
        CHECK(p.run("<link id=sheet rel=stylesheet href='' HREF=second.css>"));
        auto* sheet = p.doc->get_element_by_id("sheet");
        CHECK(sheet != nullptr);
        CHECK(sheet->has_attribute("href"));
        CHECK(sheet->get_attribute("href").empty());
    }
    {
        P p;
        CHECK(p.run("<div id=root data-n=\"3\"><span id=inner>t</span></div>"));
        auto* root = p.doc->get_element_by_id("root");
        CHECK(root != nullptr);
        CHECK(root->get_attribute("data-n") == "3");
        CHECK(p.doc->get_element_by_id("inner") != nullptr);
    }
}

namespace {
std::string chrome_shape_of_children(const Node& n);
std::string chrome_shape(const Node& n) {
    if (n.node_type() == NodeType::Text) return "\"" + std::string(static_cast<const TextNode&>(n).data()) + "\"";
    if (!n.is_element()) return "";
    const auto& e = static_cast<const Element&>(n);
    std::string s(e.tag_name());
    for (size_t i = 0; i < e.attributes().size(); ++i)
        s += "[" + std::string(e.attributes().name_at(i)) + "=" + std::string(e.attributes().value_at(i)) + "]";
    s += "(";
    return s + chrome_shape_of_children(n) + ")";
}
// Text on both sides of an ignored tag is one node in Chrome and two here.
std::string chrome_shape_of_children(const Node& n) {
    std::string s;
    bool after_text = false;
    for (const auto& c : n.children()) {
        const std::string w = chrome_shape(*c);
        if (w.empty()) continue;
        const bool text = c->node_type() == NodeType::Text;
        if (text && after_text) {
            s.pop_back();
            s += w.substr(1);
        } else {
            if (!s.empty()) s += ",";
            s += w;
        }
        after_text = text;
    }
    return s;
}
const Node* body_of(const Node& n) {
    if (n.is_element() && static_cast<const Element&>(n).tag_name() == "body") return &n;
    for (const auto& c : n.children()) if (const Node* b = body_of(*c)) return b;
    return nullptr;
}
} // namespace

namespace {
using ShapeCase = std::pair<const char*, const char*>;
// What a lenient parse puts in the body, against what Chrome's DOMParser does.
void check_body_shapes(const std::vector<ShapeCase>& cases) {
    for (const auto& [html, expected] : cases) {
        P p;
        CHECK(p.run(html, false));
        const Node* body = p.doc ? body_of(*p.doc) : nullptr;
        CHECK_EQ(body ? chrome_shape_of_children(*body) : "", expected);
    }
}
} // namespace

// Formatting elements across a closed paragraph, and the "Noah's Ark" limit
// of three identical entries. Expected trees are Chromium's, serialized the
// same way (Playwright, headless Chromium 1194, document.body's children).
void test_html_formatting_reconstruction_matches_chrome() {
    const std::vector<ShapeCase> cases = {
        {"<p><b><b><b><b>x</p>y",
         "p(b(b(b(b(\"x\"))))),b(b(b(\"y\")))"},
        {"<div><b class=a><b class=a><b class=a><b class=a>x</div>y",
         "div(b[class=a](b[class=a](b[class=a](b[class=a](\"x\"))))),b[class=a](b[class=a](b[class=a](\"y\")))"},
        {"<p><i><i><i><i><i>x</p>y",
         "p(i(i(i(i(i(\"x\")))))),i(i(i(\"y\")))"},
        {"<p><b id=1><b id=2><b id=3><b id=4>x</p>y",
         "p(b[id=1](b[id=2](b[id=3](b[id=4](\"x\"))))),b[id=1](b[id=2](b[id=3](b[id=4](\"y\"))))"},
        {"<p><b><i><b><i><b><i><b>x</p>y",
         "p(b(i(b(i(b(i(b(\"x\")))))))),i(b(i(b(i(b(\"y\"))))))"},
        {"<b><b><b><b>x</b></b></b></b>y",
         "b(b(b(b(\"x\")))),\"y\""},
        {"<p>a<b>b</p>c",
         "p(\"a\",b(\"b\")),b(\"c\")"},
        {"<a href=x><div>t</div></a>",
         "a[href=x](div(\"t\"))"},
    };
    check_body_shapes(cases);
}

// What a browser reads from markup with mistakes in it, as Chrome builds it:
// nothing refuses the document, and each mistake is reported once.
void test_html_tokenizer_recovery_matches_chrome() {
    struct Case { const char* html; const char* body; int reported; };
    const Case cases[] = {
        {"<p>HP < 50</p>", "p('HP < 50')", 1},
        {"<p>1 << 2</p>", "p('1 << 2')", 2},
        {"a <", "'a <'", 1},
        {"a </", "'a </'", 1},
        {"<1bad>b", "'<1bad>b'", 1},
        {"</ x>b", "'b'", 1},
        {"</>b", "'b'", 1},
        {"<?xml version=\"1.0\"?><p>x</p>", "p('x')", 1},
        {"<p>x</p><!b>y", "p('x') 'y'", 1},
        {"<p>x</p><![CDATA[x > y]]>z", "p('x') ' y]]>z'", 1},
        {"x<!-- unterminated <p>a</p>", "'x'", 1},
        {"<p>x</p><!-->y", "p('x') 'y'", 1},
        {"<p>x</p><!--->y-->", "p('x') 'y-->'", 1},
        {"<p>x</p><!-- a --!>y", "p('x') 'y'", 1},
        {"<p>x</p><!-- a -- b -->y", "p('x') 'y'", 0},
        {"x<!doctype", "'x'", 1},
        {"a<div", "'a'", 1},
        {"<p>a</p><p title='unclosed>b</p>", "p('a')", 1},
        {"<p>a</p x=\">\">y", "p('a') 'y'", 1},
        {"<p>a</p/>y", "p('a') 'y'", 1},
        {"<div>a</div", "div('a')", 2},   // the end tag, and the element it left open
        {"<textarea>a</textarea x>y", "textarea('a') 'y'", 1},
        {"<o:p>x</o:p>y", "o:p('x') 'y'", 0},
        {"<x.y a=1>t</x.y>z", "x.y('t') 'z'", 0},
    };
    for (const Case& c : cases) {
        P p;
        std::vector<HtmlParseError> reported;
        CHECK(p.run(c.html, /*strict=*/false, &reported));
        if (!p.doc) continue;
        const std::string html = shape(p.doc.get());
        CHECK_EQ(std::string(c.html) + " " + html, std::string(c.html) + " html(head body(" + c.body + "))");
        CHECK_EQ(std::string(c.html) + " " + std::to_string(reported.size()),
                 std::string(c.html) + " " + std::to_string(c.reported));
    }
    struct Attribute { const char* html; const char* name; const char* value; int reported; };
    const Attribute attributes[] = {
        {"<img src=icons/a.png>", "src", "icons/a.png", 0},
        {"<img src=a.png/>", "src", "a.png/", 0},
        {"<p a=/>", "a", "/", 0},
        {"<p / class=x>", "class", "x", 1},
        {"<p/class=x>", "class", "x", 1},
        {"<p =x>", "=x", "", 1},
        {"<p ==x>", "=", "x", 1},
        {"<p \"x\">", "\"x\"", "", 1},
        {"<p a'b=c>", "a'b", "c", 1},
        {"<p a=b'c>", "a", "b'c", 0},
        {"<p a=>", "a", "", 0},
    };
    for (const Attribute& c : attributes) {
        P p;
        std::vector<HtmlParseError> reported;
        CHECK(p.run(c.html, /*strict=*/false, &reported));
        if (!p.doc) continue;
        const Element& e = static_cast<Element&>(*p.doc->children()[0]->children()[1]->children()[0]);
        CHECK(e.has_attribute(c.name));
        CHECK_EQ(std::string(c.html) + " " + std::string(e.get_attribute(c.name)) + " " + std::to_string(reported.size()),
                 std::string(c.html) + " " + c.value + " " + std::to_string(c.reported));
    }
    // Start tags that close an open <p>, and those that close a cell, its row
    // and its row group.
    const std::pair<const char*, const char*> closing[] = {
        {"<p>a<details>b</details>c", "p('a') details('b') 'c'"},
        {"<p>a<dialog>b</dialog>c", "p('a') dialog('b') 'c'"},
        {"<p>a<fieldset>b</fieldset>c", "p('a') fieldset('b') 'c'"},
        {"<p>a<figure>b</figure>c", "p('a') figure('b') 'c'"},
        {"<p>a<menu>b</menu>c", "p('a') menu('b') 'c'"},
        {"<p>a<search>b</search>c", "p('a') search('b') 'c'"},
        {"<p>a<b>x<figure>b</figure>c", "p('a' b('x')) figure(b('b')) b('c')"},
        {"<ul><li><p>a<li>b</ul>", "ul(li(p('a')) li('b'))"},
        {"<ul><li><p>a<b>x<li>b</ul>", "ul(li(p('a' b('x'))) li(b('b')))"},
        {"<p>a<button>b</button>c", "p('a' button('b') 'c')"},
        {"<table><tbody><tr><td>a<tbody><tr><td>b</table>", "table(tbody(tr(td('a'))) tbody(tr(td('b'))))"},
        {"<table><thead><tr><th>a<tfoot><tr><td>b</table>", "table(thead(tr(th('a'))) tfoot(tr(td('b'))))"},
        {"<table><caption>a<tbody><tr><td>b</table>", "table(caption('a') tbody(tr(td('b'))))"},
        {"<table><colgroup><col><tbody><tr><td>b</table>", "table(colgroup(col) tbody(tr(td('b'))))"},
    };
    for (const auto& [html, body] : closing) {
        P p;
        CHECK(p.run(html, /*strict=*/false));
        if (p.doc) CHECK_EQ(shape(p.doc.get()), "html(head body(" + std::string(body) + "))");
    }
    // A construct that never ends is reported where it starts.
    P p;
    std::vector<HtmlParseError> reported;
    CHECK(p.run("<p>a</p>\n <!-- b\n\n", /*strict=*/false, &reported));
    CHECK(reported.size() == 1 && reported[0].line == 2 && reported[0].column == 2);
}

// A byte order mark is not text, which would have opened the body.
void test_html_byte_order_mark() {
    P p;
    CHECK(p.run("\xEF\xBB\xBF<title>t</title><p>x</p>"));
    CHECK_EQ(shape(p.doc.get()), "html(head(title('t')) body(p('x')))");
}

// An end tag closes what is open inside its element, up to a table cell, a
// template or the like; one with no meaning of its own (</span>, </x>) is
// ignored when a block is open inside it.
void test_html_end_tag_scope_matches_chrome() {
    check_body_shapes({
        {"<span>a<div>b</span>c</div>d", "span(\"a\",div(\"bc\"),\"d\")"},
        {"<x>a<div>b</x>c</div>d", "x(\"a\",div(\"bc\"),\"d\")"},
        {"<x><li>a</x>b", "x(li(\"ab\"))"},
        {"<span><x>a</span>b", "span(x(\"a\")),\"b\""},
        {"<x><dialog>a</x>b", "x(dialog(\"a\")),\"b\""},
        {"<div><section>a</div>b", "div(section(\"a\")),\"b\""},
        {"<div><span>a</div>b", "div(span(\"a\")),\"b\""},
        {"<div><button>a</div>b", "div(button(\"a\")),\"b\""},
        {"<button><div>a</button>b", "button(div(\"a\")),\"b\""},
        {"<dialog><div>a</dialog>b", "dialog(div(\"a\")),\"b\""},
        {"<div><table><tbody><tr><td>a</div>b</table>c", "div(table(tbody(tr(td(\"ab\")))),\"c\")"},
        {"<div><ul><li>a</div>b", "div(ul(li(\"a\"))),\"b\""},
        {"<table><tbody><tr><td>a<div>b</table>c", "table(tbody(tr(td(\"a\",div(\"b\"))))),\"c\""},
    });
}
