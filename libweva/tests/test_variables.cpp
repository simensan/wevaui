#include "check.h"
#include "weva/cascade.h"
#include "weva/computed_style.h"
#include "weva/dom.h"
#include "weva/html.h"
#include "weva/variable_resolver.h"
#include <memory>
#include <string>

using namespace weva;

namespace {
std::string res(std::string_view v, const ComputedStyle& s, bool* ok) {
    std::string out;
    *ok = resolve_variables(v, s, &out);
    return out;
}
} // namespace

void test_variables() {
    ComputedStyle s;
    s.set("--ink", "#123456");
    s.set("--size", "12px");
    s.set("--nested", "var(--ink)");
    s.set("--empty", "");

    bool ok = false;

    // ---- plain substitution
    CHECK(res("var(--ink)", s, &ok) == "#123456" && ok);
    CHECK(res("1px solid var(--ink)", s, &ok) == "1px solid #123456" && ok);
    CHECK(res("var(--size) var(--size)", s, &ok) == "12px 12px" && ok);

    // ---- values with no var() pass through untouched
    CHECK(res("red", s, &ok) == "red" && ok);

    // ---- case-insensitive function name
    CHECK(res("VAR(--ink)", s, &ok) == "#123456" && ok);

    // ---- nested references resolve transitively
    CHECK(res("var(--nested)", s, &ok) == "#123456" && ok);

    // ---- fallbacks
    CHECK(res("var(--missing, blue)", s, &ok) == "blue" && ok);
    CHECK(res("var(--missing, var(--ink))", s, &ok) == "#123456" && ok);
    // a fallback may itself contain commas
    CHECK(res("var(--missing, 1px, 2px)", s, &ok) == "1px, 2px" && ok);
    // a defined variable ignores its fallback
    CHECK(res("var(--ink, red)", s, &ok) == "#123456" && ok);

    // ---- §3: an unresolvable var() with NO fallback makes the whole
    // declaration invalid at computed-value time. It must NOT degrade to an
    // empty substitution — the caller has to drop the declaration entirely.
    res("var(--missing)", s, &ok);
    CHECK(!ok);
    res("1px solid var(--missing)", s, &ok);
    CHECK(!ok);
    // one bad var() taints the value even when another resolves
    res("var(--ink) var(--missing)", s, &ok);
    CHECK(!ok);

    // ---- empty text stands for an unset property (an empty value is a space)
    CHECK(res("var(--empty, fallback)", s, &ok) == "fallback" && ok);

    // ---- a malformed first argument is invalid; fallback still honoured
    res("var(notaname)", s, &ok);
    CHECK(!ok);
    CHECK(res("var(notaname, ok)", s, &ok) == "ok" && ok);

    // ---- §3.1 cycles: every property in the cycle is invalid
    {
        ComputedStyle c;
        c.set("--a", "var(--b)");
        c.set("--b", "var(--a)");
        res("var(--a)", c, &ok);
        CHECK(!ok);
        // self-reference is a cycle of one
        ComputedStyle d;
        d.set("--x", "var(--x)");
        res("var(--x)", d, &ok);
        CHECK(!ok);
    }

    // ---- §3.1: a fallback must NOT rescue a cycle member. This is the
    // subtle one — the fallback would otherwise resolve through the still-open
    // stack frame and paper over the cycle.
    {
        ComputedStyle c;
        c.set("--a", "var(--b)");
        c.set("--b", "var(--a, safe)");
        res("var(--a)", c, &ok);
        CHECK(!ok);
    }

    // ---- the use's own fallback does stand in for a cyclic name, only the
    // names in the cycle are invalid, and a fallback may use the name again
    {
        ComputedStyle c;
        c.set("--a", "var(--b, green)");
        c.set("--b", "var(--c)");
        c.set("--c", "var(--b, blue)");
        CHECK(res("var(--b, red)", c, &ok) == "red" && ok);
        CHECK(res("var(--a, red)", c, &ok) == "green" && ok);
        CHECK(res("var(--nope, var(--nope, red))", c, &ok) == "red" && ok);
    }

    // ---- unbalanced parens emit the remainder verbatim rather than looping
    CHECK(res("var(--ink", s, &ok) == "var(--ink" && ok);

    // ---- deep nesting terminates instead of recursing without bound
    {
        ComputedStyle c;
        for (int i = 0; i < 100; ++i) {
            c.set("--v" + std::to_string(i), "var(--v" + std::to_string(i + 1) + ")");
        }
        c.set("--v100", "done");
        res("var(--v0)", c, &ok);   // exceeds the depth cap; must return, not hang
        CHECK(!ok);
    }
}

void test_var_shorthand_expands_at_its_cascade_position() {
    // `.row { border-bottom: 1px solid var(--e) }` followed by
    // `.row:last-child { border-bottom: none }`: the shorthand expands where
    // it sits in the cascade, so the later longhand wins on the last row.
    SymbolTable symbols;
    HtmlParseError he;
    ParseOptions o;
    o.strict = false;
    auto doc = parse_html("<section id=s><div id=a class=row></div><div id=b class=row></div></section>",
                          &symbols, o, &he);
    CHECK(static_cast<bool>(doc));
    Stylesheet sheet;
    CssParseError ce;
    CHECK(parse_stylesheet(":root, section { --e: #123 }"
                           ".row { border-bottom: 1px solid var(--e) }"
                           ".row:last-child { border-bottom: none }",
                           false, &sheet, &ce));
    CascadeEngine eng;
    eng.add_stylesheet(&sheet, DeclarationOrigin::Author);
    NullStateProvider st;
    ComputedStyle sec, a, b;
    eng.compute(*doc->get_element_by_id("s"), st, nullptr, &sec);
    eng.compute(*doc->get_element_by_id("a"), st, &sec, &a);
    eng.compute(*doc->get_element_by_id("b"), st, &sec, &b);
    CHECK(a.get("border-bottom-width") == "1px");
    CHECK(a.get("border-bottom-style") == "solid");
    CHECK(a.get("border-bottom-color") == "#123");
    CHECK(b.get("border-bottom-style") == "none");
}

// CSS Variables §2.3: a var() in a custom property is substituted on the
// element that declares it, and descendants inherit the result. Every expected
// value is what Chrome computes.
void test_custom_property_computes_where_declared() {
    struct Case { const char* css; const char* attributes; const char* property; const char* expected; };
    const Case cases[] = {
        // --btn was computed on :root, before .dark changed --accent.
        {"color: var(--btn)", "", "color", "red"},
        {"color: var(--btn)", "", "--btn", "red"},
        {"color: var(--deep)", "", "color", "red"},
        {"--btn: var(--accent); color: var(--btn)", "", "color", "blue"},
        {"--accent: lime; --btn: var(--accent); color: var(--btn)", "", "color", "lime"},
        {"color: var(--t)", "style='--accent: teal; --t: var(--accent)'", "color", "teal"},
        // Invalid ones hide what they would inherit; the use's fallback stands in.
        {"color: var(--a, teal)", "", "color", "teal"},
        {"--c: var(--a, navy); color: var(--c)", "", "color", "navy"},
        {"--accent: var(--nope); color: var(--accent, teal)", "", "color", "teal"},
        {"--accent: var(--nope); color: var(--accent, teal)", "", "--accent", ""},
        {"--accent: var(--accent); color: var(--accent, teal)", "", "color", "teal"},
        {"--accent: initial; color: var(--accent, teal)", "", "color", "teal"},
        {"--accent: var(--nope, inherit); color: var(--accent, teal)", "", "color", "blue"},
        // env() and attr() too, and shorthands read the result.
        {"padding: var(--safe) 2px", "", "padding-top", "0px"},
        {"padding: var(--bad, 3px)", "", "padding-top", "3px"},
        {"--w: attr(data-w px, 1px); width: var(--w)", "data-w=33", "width", "33px"},
        {"--pad: 3px var(--q, 4px); padding: var(--pad)", "", "padding-left", "4px"},
        // A registered property that is invalid is `unset`.
        {"padding-left: var(--len)", "", "padding-left", "7px"},
        {"--len: var(--accent); padding-left: var(--len)", "", "padding-left", "7px"},
        {"--len: var(--nope); padding-left: var(--len)", "", "padding-left", "7px"},
        {"--len: blue; padding-left: var(--len)", "", "padding-left", "7px"},
        {"--len: initial; padding-left: var(--len)", "", "padding-left", "5px"},
        {"--own: var(--nope); color: var(--own)", "", "color", "lime"},
        {"--z: var(--own); color: var(--z)", "", "color", "lime"},
        {"--any: var(--nope); color: var(--any, teal)", "", "color", "teal"},
        {"--any: initial; color: var(--any, teal)", "", "color", "pink"},
        {"color: var(--none, red)", "", "color", "red"},
        {"--none: teal; color: var(--none, red)", "", "color", "teal"},
        // An empty value is a value, and no other property's.
        {"--e: ; color: var(--e, red)", "", "color", "black"},
        {"--e: ; --f: var(--e); color: var(--f, red)", "", "color", "black"},
        {"--f: var(--nope,); color: var(--f, red)", "", "color", "black"},
        {"--e:; color: var(--e) red", "", "color", "red"},
        {"--e:; padding: var(--e) 3px var(--e) 4px", "", "padding-left", "4px"},
        // An important declaration beats a style attribute.
        {"--accent: teal !important; color: var(--accent)", "style='--accent: navy'", "color", "teal"},
        // A chain of a hundred names is past the depth that is resolved, but
        // its end is not.
        {"padding-left: var(--v90)", "", "padding-left", "3px"},
    };
    std::string root = "@property --len { syntax: '<length>'; inherits: true; initial-value: 5px }"
                       "@property --own { syntax: '<color>'; inherits: false; initial-value: lime }"
                       "@property --any { syntax: '*'; inherits: true; initial-value: pink }"
                       "@property --none { syntax: '*'; inherits: false }"
                       "html { --any: gold; --none: gold; --accent: red; --btn: var(--accent); --deep: var(--btn); --a: var(--b, green);"
                       " --b: var(--a, blue); --len: 7px; --safe: env(safe-area-inset-top, 9px); --bad: env(nope) }"
                       "body { --accent: blue }";
    for (int i = 0; i < 100; ++i)
        root += "html { --v" + std::to_string(i) + ": var(--v" + std::to_string(i + 1) + ") }";
    root += "html { --v100: 3px }";

    const auto compute = [&](const std::string& css, const char* attributes, const char* pseudo, ComputedStyle out[3]) {
        SymbolTable symbols;
        HtmlParseError he;
        ParseOptions o;
        o.strict = false;
        const auto doc = parse_html("<p id=t " + std::string(attributes) + ">x</p>", &symbols, o, &he);
        Stylesheet sheet;
        CssParseError ce;
        CHECK(parse_stylesheet(root + css, false, &sheet, &ce));
        CascadeEngine engine;
        engine.add_stylesheet(&sheet, DeclarationOrigin::Author);
        NullStateProvider state;
        Element& p = *doc->get_element_by_id("t");
        Element& body = static_cast<Element&>(*p.parent());
        ComputedStyle inner;
        engine.compute(static_cast<Element&>(*body.parent()), state, nullptr, &out[0]);
        engine.compute(body, state, &out[0], &out[1]);
        engine.compute(p, state, &out[1], pseudo ? &inner : &out[2]);
        if (!pseudo) return std::string();
        CHECK(engine.compute_pseudo_element(p, "before", state, inner, &out[2]));
        return std::string(out[2].get(pseudo));
    };
    for (const Case& c : cases) {
        ComputedStyle styles[3];
        compute("#t { " + std::string(c.css) + " }", c.attributes, nullptr, styles);
        CHECK_EQ(std::string(c.css) + " = " + std::string(styles[2].get(c.property)),
                 std::string(c.css) + " = " + c.expected);
    }
    ComputedStyle styles[3];
    CHECK_EQ(compute("#t::before { --accent: teal; --p: var(--accent); color: var(--p) }", "", "color", styles), "teal");
    CHECK_EQ(compute("#t::before { color: var(--btn) }", "", "color", styles), "red");
    CHECK_EQ(compute("#t { --own: navy } #t::before { color: var(--own) }", "", "color", styles), "lime");
}
