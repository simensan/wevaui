#include "check.h"
#include "weva/css_rule.h"
#include <string>

using namespace weva;

namespace {

struct P {
    Stylesheet sheet;
    CssParseError err;
    bool run(std::string_view src, bool strict = true) {
        err = CssParseError{};
        return parse_stylesheet(src, strict, &sheet, &err);
    }
    // Bounds-checked: a parse that yields no rules must fail the CHECK, not
    // index off the end of the vector.
    StyleRule* style(std::size_t i) {
        if (i >= sheet.rules.size() || sheet.rules[i]->kind() != RuleKind::Style) return nullptr;
        return static_cast<StyleRule*>(sheet.rules[i].get());
    }
    GenericAtRule* at(std::size_t i) {
        if (i >= sheet.rules.size() || sheet.rules[i]->kind() != RuleKind::At) return nullptr;
        return static_cast<GenericAtRule*>(sheet.rules[i].get());
    }
};

} // namespace

void test_css_parser() {
    // ---- selectors, declarations, lowercasing, trimming
    {
        P p;
        CHECK(p.run(".a, .b > c { Color : red ; margin:0 auto }"));
        CHECK(p.sheet.rules.size() == 1);
        auto* r = p.style(0);
        CHECK(r != nullptr);
        CHECK(r && r->selectors.size() == 2);
        CHECK(r->selectors[0] == ".a");
        CHECK(r->selectors[1] == ".b > c");
        CHECK(r->declarations.size() == 2);
        CHECK(r->declarations[0].property == "color");   // property lowercased
        CHECK(r->declarations[0].value_text == "red");   // value trimmed, case kept
        CHECK(r->declarations[1].property == "margin");
        CHECK(r->declarations[1].value_text == "0 auto");
    }

    // ---- value text is REBUILT from tokens, not sliced from source
    {
        P p;
        CHECK(p.run("a{background:url(x.png) no-repeat;content:\"q\";width:calc(1px + 2%)}"));
        auto* r = p.style(0);
        CHECK(r != nullptr);
        if (!r) return;
        CHECK(r->declarations[0].value_text == "url(x.png) no-repeat");
        CHECK(r->declarations[1].value_text == "\"q\"");
        CHECK(r->declarations[2].value_text == "calc(1px + 2%)");
    }

    // ---- !important, including the last-bang rule
    {
        P p;
        CHECK(p.run("a{color:red !important;margin:0!IMPORTANT;top:1px !x !important}"));
        auto* r = p.style(0);
        CHECK(r != nullptr);
        if (!r) return;
        CHECK(r->declarations[0].important && r->declarations[0].value_text == "red");
        CHECK(r->declarations[1].important && r->declarations[1].value_text == "0");
        // C# keeps overwriting `candidate` rather than breaking, so the LAST
        // top-level '!' wins and "!x" stays in the value.
        CHECK(r->declarations[2].important);
        CHECK(r->declarations[2].value_text == "1px !x");
    }

    // ---- a '!' inside a string or parens is not top level
    {
        P p;
        CHECK(p.run("a{content:\"!important\";width:calc(1px)}"));
        auto* r = p.style(0);
        CHECK(r != nullptr);
        if (!r) return;
        CHECK(!r->declarations[0].important);
        CHECK(!r->declarations[1].important);
    }

    // ---- an empty value is rejected, and it takes the NEXT declaration with it.
    //
    // TryParseDeclaration consumes the terminating ';' BEFORE it checks
    // sawNonWs, so on failure the caller's SkipDeclaration starts after that
    // semicolon and runs to the next one — swallowing `margin:0`. Chrome keeps
    // `margin:0` here, so this is a real C#/Chrome divergence. Reproduced
    // rather than fixed, per the standing rule; flagged in PORT_PLAN.md.
    {
        P p;
        CHECK(p.run("a{color:;margin:0}", /*strict=*/false));
        auto* r = p.style(0);
        CHECK(r != nullptr);
        CHECK(r->declarations.empty());
    }

    // ---- an empty value at the END of a block loses only itself
    {
        P p;
        CHECK(p.run("a{margin:0;color:}", /*strict=*/false));
        auto* r = p.style(0);
        CHECK(r != nullptr);
        CHECK(r->declarations.size() == 1);
        CHECK(r->declarations[0].property == "margin");
    }

    // ---- at-rules: statement form and block form
    {
        P p;
        CHECK(p.run("@charset \"utf-8\"; @media (min-width:600px){ a{color:red} }"));
        CHECK(p.sheet.rules.size() == 2);
        auto* c = p.at(0);
        CHECK(c && c->name == "charset" && !c->has_block);
        CHECK(c->prelude == "\"utf-8\"");
        auto* m = p.at(1);
        CHECK(m && m->name == "media" && m->has_block);
        CHECK(m->prelude == "(min-width:600px)");
        CHECK(m->nested_rules.size() == 1);
        auto* inner = static_cast<StyleRule*>(m->nested_rules[0].get());
        CHECK(inner->selectors[0] == "a");
        CHECK(inner->declarations[0].property == "color");
    }

    // ---- at-rule names lowercase; prelude keeps its case
    {
        P p;
        CHECK(p.run("@MEDIA Screen { a{b:c} }"));
        CHECK(p.at(0)->name == "media");
        CHECK(p.at(0)->prelude == "Screen");
    }

    // ---- CSS nesting: declarations and nested rules coexist
    {
        P p;
        CHECK(p.run("a{color:red; &:hover{color:blue} .child{top:0} @media x{b{c:d}}}"));
        auto* r = p.style(0);
        CHECK(r != nullptr);
        if (!r) return;
        CHECK(r->declarations.size() == 1);
        CHECK(r->nested_rules.size() == 3);
        CHECK(static_cast<StyleRule*>(r->nested_rules[0].get())->selectors[0] == "&:hover");
        CHECK(static_cast<StyleRule*>(r->nested_rules[1].get())->selectors[0] == ".child");
        CHECK(r->nested_rules[2]->kind() == RuleKind::At);
    }

    // ---- the ident-colon ambiguity: `color:red` is a declaration,
    // `a:hover{}` is a nested rule. Resolved by scanning to `{` vs `;`/`}`.
    {
        P p;
        CHECK(p.run("x{ color:red; a:hover{top:0} }"));
        auto* r = p.style(0);
        CHECK(r != nullptr);
        if (!r) return;
        CHECK(r->declarations.size() == 1 && r->declarations[0].property == "color");
        CHECK(r->nested_rules.size() == 1);
        CHECK(static_cast<StyleRule*>(r->nested_rules[0].get())->selectors[0] == "a:hover");
    }

    // ---- `::` is always a nested selector
    {
        P p;
        CHECK(p.run("x{ a::before{top:0} }"));
        CHECK(p.style(0)->nested_rules.size() == 1);
    }

    // ---- lenient recovery: a bad rule must not eat the rest of the sheet
    {
        P p;
        CHECK(p.run("a{color:@@@;} b{top:1px} }} c{left:2px}", /*strict=*/false));
        bool saw_b = false, saw_c = false;
        for (auto& r : p.sheet.rules) {
            if (r->kind() != RuleKind::Style) continue;
            auto* s = static_cast<StyleRule*>(r.get());
            for (auto& sel : s->selectors) {
                if (sel == "b") saw_b = true;
                if (sel == "c") saw_c = true;
            }
        }
        CHECK(saw_b);
        CHECK(saw_c);
    }

    // ---- deep nesting is capped rather than overflowing the stack
    {
        std::string hostile;
        for (int i = 0; i < 2000; ++i) hostile += "@media all{";
        hostile += "a{color:red}";
        for (int i = 0; i < 2000; ++i) hostile += "}";
        P p;
        CHECK(p.run(hostile, /*strict=*/false));   // must terminate, not crash
    }

    // ---- unterminated block: strict reports, lenient survives
    {
        P p;
        CHECK(!p.run("a{color:red"));
        CHECK(p.err.message == "Unterminated declaration block");

        P p2;
        CHECK(p2.run("a{color:red", /*strict=*/false));
        CHECK(p2.style(0)->declarations[0].value_text == "red");
    }

    // ---- inline declarations (a style="" body)
    {
        std::vector<Declaration> d;
        CssParseError e;
        CHECK(parse_inline_declarations("color:red; MARGIN : 0 auto ", true, &d, &e));
        CHECK(d.size() == 2);
        CHECK(d[0].property == "color" && d[0].value_text == "red");
        CHECK(d[1].property == "margin" && d[1].value_text == "0 auto");
    }

    // Reconstructing a declaration must preserve decoded punctuation, digits
    // and control characters when its value is tokenized again by a consumer.
    {
        for (const char* source : {R"CSS(local(No\ Such\,Face))CSS", R"CSS(\31 x -\32 x \- \: \01f41f)CSS",
                                   R"CSS("a\a b\9 c" url(a\29 b) @\31 rule #\31 23 10\31 x)CSS"}) {
            std::vector<CssToken> before, after;
            CssParseError error;
            CHECK(CssTokenizer(source).tokenize(&before, &error));
            std::string serialized;
            for (const auto& token : before) serialized += css_token_source(token);
            CHECK(CssTokenizer(serialized).tokenize(&after, &error));
            // URL serialization may legitimately become a quoted function;
            // after one pass its representation must remain stable.
            std::string repeated;
            for (const auto& token : after) repeated += css_token_source(token);
            CHECK(serialized == repeated);
            if (std::string_view(source).find("url(") == std::string_view::npos) {
                CHECK(before.size() == after.size());
                if (before.size() == after.size()) for (size_t i = 0; i < before.size(); ++i) {
                    CHECK(before[i].kind == after[i].kind);
                    CHECK(before[i].text == after[i].text);
                }
            }
        }
    }

    // ---- empty and whitespace-only sheets
    {
        P p;
        CHECK(p.run(""));
        CHECK(p.sheet.rules.empty());
        P p2;
        CHECK(p2.run("   \n/* c */  "));
        CHECK(p2.sheet.rules.empty());
    }
}

namespace {
std::string sheet_text(const std::vector<RulePtr>& rules) {
    std::string out;
    for (const RulePtr& r : rules) {
        const auto* style = r->kind() == RuleKind::Style ? static_cast<const StyleRule*>(r.get()) : nullptr;
        const auto* at = style ? nullptr : static_cast<const GenericAtRule*>(r.get());
        if (style) {
            for (size_t i = 0; i < style->selectors.size(); ++i) out += (i ? "," : "") + style->selectors[i];
        } else {
            out += "@" + at->name + " " + at->prelude;
        }
        out += "{";
        for (const Declaration& d : style ? style->declarations : at->declarations)
            out += d.property + ":" + d.value_text + (d.important ? "!" : "") + ";";
        out += sheet_text(style ? style->nested_rules : at->nested_rules) + "}";
    }
    return out;
}
} // namespace

// One mistake costs its own declaration or rule and nothing after it. What is
// left of each sheet is what Chrome's CSSStyleSheet keeps.
void test_css_error_recovery_matches_chrome() {
    const std::pair<const char*, const char*> cases[] = {
        // A closer too many.
        {".a{transform:translate(10px));color:red} .b{color:blue}", ".a{color:red;}.b{color:blue;}"},
        {".a{width:10px];color:red} .b{color:blue}", ".a{color:red;}.b{color:blue;}"},
        {".a{width:10px)}.b{top:1px}", ".a{}.b{top:1px;}"},
        {".a{--x:a)b;color:red}", ".a{color:red;}"},
        {".a{&:not(.x)){top:1px} color:red}.b{color:blue}", ".a{&:not(.x)){top:1px;}{color:red;}}.b{color:blue;}"},
        {".a) .c{top:1px} .b{color:blue}", ".a) .c{top:1px;}.b{color:blue;}"},
        {"@import url(x.css) ) ; .b{top:1px}", "@import url(x.css) ){}.b{top:1px;}"},
        // Nothing at all is a value for a custom property only.
        {".a{--x: ;--y:;--z:!important;color: ;top: !important;left:1px}", ".a{--x: ;--y: ;--z: !;left:1px;}"},
        // One closer inside the other kind of block is only a token.
        {".a{top:(];color:red) ;left:1px}.b{color:blue}", ".a{top:(];color:red);left:1px;}.b{color:blue;}"},
        {".a{x:[;];top:1px}", ".a{x:[;];top:1px;}"},
        // A bad last declaration leaves the rule's own brace alone.
        {".clearfix{*zoom:1}.b{color:blue}", ".clearfix{}.b{color:blue;}"},
        {".a{color red}.b{color:blue}", ".a{}.b{color:blue;}"},
        {".a{color red;top:1px}.b{color:blue}", ".a{top:1px;}.b{color:blue;}"},
        {".a{b{top:1px}.c}.d{top:2px}", ".a{b{top:1px;}}.d{top:2px;}"},
        {"@media all{.a{color:red}.c}.d{top:2px}", "@media all{.a{color:red;}}.d{top:2px;}"},
    };
    for (const auto& [css, expected] : cases) {
        P p;
        CHECK(p.run(css, /*strict=*/false));
        CHECK_EQ(sheet_text(p.sheet.rules), expected);
    }
    // Nested past the depth limit, a rule is skipped with its brace kept too.
    std::string deep;
    for (int i = 0; i < 200; ++i) deep += "@media all{";
    deep += ".a}";
    for (int i = 0; i < 199; ++i) deep += "}";
    deep += ".b{top:1px}";
    P p;
    CHECK(p.run(deep, /*strict=*/false));
    CHECK(p.sheet.rules.size() == 2);
}

// A file saved as "UTF-8 with BOM" keeps its first rule, or its first import.
void test_byte_order_mark() {
    P p;
    CHECK(p.run("\xEF\xBB\xBF:root{--ink:red}"));
    CHECK_EQ(sheet_text(p.sheet.rules), ":root{--ink:red;}");
    CHECK(p.run("\xEF\xBB\xBF@import 'a.css';"));
    CHECK_EQ(sheet_text(p.sheet.rules), "@import \"a.css\"{}");
}
