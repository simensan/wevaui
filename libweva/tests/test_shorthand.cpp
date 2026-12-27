#include "check.h"
#include "weva/shorthand.h"
#include <string>
#include <utility>
#include <vector>

using namespace weva;

namespace {

// "prop=value;prop=value" for the expansion of `name: value`, or "<not a
// shorthand>" / "<none>" for the two ways nothing is emitted.
std::string expand(std::string_view name, std::string_view value) {
    std::vector<ShorthandLonghand> out;
    if (!expand_shorthand(name, value, &out)) return "<not a shorthand>";
    if (out.empty()) return "<none>";
    std::string s;
    for (const ShorthandLonghand& lh : out) {
        if (!s.empty()) s += ';';
        s += std::string(lh.property) + "=" + lh.value;
    }
    return s;
}

std::string tokens(std::string_view v) {
    std::string s;
    for (std::string_view t : tokenize_shorthand(v)) {
        if (!s.empty()) s += '|';
        s += std::string(t);
    }
    return s;
}

} // namespace

void test_shorthand_tokenizer() {
    CHECK(expand("container","Card / inline-size")=="container-name=Card;container-type=inline-size");
    CHECK(expand("container","Card Hud/size")=="container-name=Card Hud;container-type=size");
    CHECK(expand("container","Card")=="container-name=Card;container-type=normal");
    CHECK(expand("container","inherit")=="container-name=inherit;container-type=inherit");
    CHECK(expand("container","/ size")=="<none>");
    CHECK(expand("container","none Card / size")=="<none>");
    CHECK(expand("container","Card / banana")=="<none>");
    CHECK_EQ(tokens("1px 2px"), "1px|2px");
    CHECK_EQ(tokens("  1px   2px  "), "1px|2px");
    // A parenthesised group is one token however much whitespace it contains.
    CHECK_EQ(tokens("calc(1px + 2px) 3px"), "calc(1px + 2px)|3px");
    CHECK_EQ(tokens("rgb(1, 2, 3) solid"), "rgb(1, 2, 3)|solid");
    // Comma and slash are tokens of their own, so a shorthand can find its
    // group separators without re-scanning.
    CHECK_EQ(tokens("1px,2px"), "1px|,|2px");
    CHECK_EQ(tokens("1px / 2px"), "1px|/|2px");
    // A quoted string is one token including its quotes, and a slash or comma
    // inside it is not a separator.
    CHECK_EQ(tokens("\"a b\" c"), "\"a b\"|c");
    CHECK_EQ(tokens("'a/b'"), "'a/b'");
    CHECK_EQ(tokens("url(a/b.png)"), "url(a/b.png)");
    CHECK_EQ(tokens(""), "");
}

void test_shorthand_edges() {
    CHECK_EQ(expand("margin", "5px"),
             "margin-top=5px;margin-right=5px;margin-bottom=5px;margin-left=5px");
    CHECK_EQ(expand("margin", "1px 2px"),
             "margin-top=1px;margin-right=2px;margin-bottom=1px;margin-left=2px");
    // Three values leave `left` mirroring `right`.
    CHECK_EQ(expand("margin", "1px 2px 3px"),
             "margin-top=1px;margin-right=2px;margin-bottom=3px;margin-left=2px");
    CHECK_EQ(expand("margin", "1px 2px 3px 4px"),
             "margin-top=1px;margin-right=2px;margin-bottom=3px;margin-left=4px");

    // `auto` is valid for margin but not for padding, which is the only
    // difference between the two.
    CHECK(expand("margin", "0 auto") != "<none>");
    CHECK_EQ(expand("padding", "0 auto"), "<none>");

    // `inset` fills the BARE side names, not `inset-*`.
    CHECK_EQ(expand("inset", "0"), "top=0;right=0;bottom=0;left=0");

    // Percentages, calc and the other math functions all survive validation.
    CHECK(expand("padding", "10%") != "<none>");
    CHECK(expand("padding", "calc(1px + 2px)") != "<none>");
    CHECK(expand("padding", "clamp(1px, 2vw, 3px)") != "<none>");

    // Five values, zero values, and a non-length all invalidate the whole
    // declaration — not just the offending side.
    CHECK_EQ(expand("margin", "1px 2px 3px 4px 5px"), "<none>");
    CHECK_EQ(expand("margin", ""), "<none>");
    CHECK_EQ(expand("padding", "1px red"), "<none>");
    // A bare number is not a length, except for the literal 0.
    CHECK_EQ(expand("padding", "5"), "<none>");
    CHECK(expand("padding", "0") != "<none>");

    // A unit no longhand takes makes the whole shorthand invalid.
    CHECK_EQ(expand("padding", "1cqw"), "<none>");
    CHECK(expand("padding", "1rem") != "<none>");

    CHECK_EQ(expand("margin-inline", "1px 2px"),
             "margin-inline-start=1px;margin-inline-end=2px");
    CHECK_EQ(expand("padding-block", "3px"),
             "padding-block-start=3px;padding-block-end=3px");
    CHECK_EQ(expand("padding-block", "auto"), "<none>");
    CHECK(expand("inset-inline", "auto") != "<none>");
}

void test_shorthand_border() {
    // Width, style and colour in any order; each omitted component resets to
    // its INITIAL value rather than being left alone.
    CHECK_EQ(expand("border-top", "solid"),
             "border-top-width=medium;border-top-style=solid;border-top-color=currentcolor");
    CHECK_EQ(expand("border-top", "2px solid red"),
             "border-top-width=2px;border-top-style=solid;border-top-color=red");
    CHECK_EQ(expand("border-top", "red solid 2px"),
             "border-top-width=2px;border-top-style=solid;border-top-color=red");
    CHECK_EQ(expand("border-top", "#abc dashed"),
             "border-top-width=medium;border-top-style=dashed;border-top-color=#abc");

    // `border` writes all twelve longhands, and puts the border image back to
    // its initial value.
    std::vector<ShorthandLonghand> out;
    CHECK(expand_shorthand("border", "1px solid black", &out));
    CHECK(out.size() == 17 && out[12].property == "border-image-source" && out[12].value == "none");

    const auto image = [](const char* source, const char* slice, const char* width, const char* outset, const char* repeat) {
        return std::string("border-image-source=") + source + ";border-image-slice=" + slice + ";border-image-width=" + width +
               ";border-image-outset=" + outset + ";border-image-repeat=" + repeat;
    };
    CHECK_EQ(expand("border-image", "url(a.png) 30"), image("url(a.png)", "30", "1", "0", "stretch"));
    CHECK_EQ(expand("border-image", "url(a.png) 30 round"), image("url(a.png)", "30", "1", "0", "round"));
    CHECK_EQ(expand("border-image", "round space 1 2 3 4 fill url(a.png)"), image("url(a.png)", "1 2 3 4 fill", "1", "0", "round space"));
    CHECK_EQ(expand("border-image", "url(a.png) fill 10% / 2px auto / 1 2px repeat"),
             image("url(a.png)", "10% fill", "2px auto", "1 2px", "repeat"));
    CHECK_EQ(expand("border-image", "url(a.png) 5 / / 3px"), image("url(a.png)", "5", "1", "3px", "stretch"));
    CHECK_EQ(expand("border-image", "linear-gradient(red, blue) 1"), image("linear-gradient(red, blue)", "1", "1", "0", "stretch"));
    CHECK_EQ(expand("border-image", "none"), image("none", "100%", "1", "0", "stretch"));
    CHECK_EQ(expand("border-image", "inherit"), image("inherit", "inherit", "inherit", "inherit", "inherit"));
    for (const char* bad : {"url(a.png) 10 round 5", "url(a.png) 10 / 2 / fill", "url(a.png) 10px", "url(a.png) -1", "url(a.png) / 2",
                            "url(a.png) 1 2 3 4 5", "url(a.png) fill", "url(a.png) url(b.png)", "url(a.png) 1 /", "round round round", "red"}) {
        if (expand("border-image", bad) != "<none>") std::printf("%s\n", bad);
        CHECK_EQ(expand("border-image", bad), "<none>");
    }

    // A repeated category, or a token in no category, invalidates the value.
    CHECK_EQ(expand("border-top", "solid dashed"), "<none>");
    CHECK_EQ(expand("border-top", "solid nonsense"), "<none>");
    CHECK_EQ(expand("border-top", "1px solid red blue"), "<none>");

    // The four-sided forms use the ordinary 1-to-4 fill.
    CHECK_EQ(expand("border-width", "1px 2px"),
             "border-top-width=1px;border-right-width=2px;"
             "border-bottom-width=1px;border-left-width=2px");
    CHECK_EQ(expand("border-style", "solid"),
             "border-top-style=solid;border-right-style=solid;"
             "border-bottom-style=solid;border-left-style=solid");
    CHECK(expand("border-color", "red blue") != "<none>");
    // Each form validates against its own category.
    CHECK_EQ(expand("border-style", "1px"), "<none>");
    CHECK_EQ(expand("border-width", "solid"), "<none>");
    CHECK_EQ(expand("border-color", "solid"), "<none>");
}

void test_shorthand_radius_and_axes() {
    // Corner fill order is TL, TR, BR, BL — NOT the top/right/bottom/left of
    // the edge shorthands.
    CHECK_EQ(expand("border-radius", "1px 2px"),
             "border-top-left-radius=1px;border-top-right-radius=2px;"
             "border-bottom-right-radius=1px;border-bottom-left-radius=2px");
    // A `/` splits horizontal from vertical radii, giving elliptical corners
    // emitted as two tokens; a circular corner collapses back to one.
    CHECK_EQ(expand("border-radius", "10px / 20px"),
             "border-top-left-radius=10px 20px;border-top-right-radius=10px 20px;"
             "border-bottom-right-radius=10px 20px;border-bottom-left-radius=10px 20px");
    CHECK_EQ(expand("border-radius", "10px / 10px"),
             "border-top-left-radius=10px;border-top-right-radius=10px;"
             "border-bottom-right-radius=10px;border-bottom-left-radius=10px");
    CHECK_EQ(expand("border-radius", "1px 2px 3px 4px 5px"), "<none>");
    CHECK_EQ(expand("border-radius", "10px /"), "<none>");

    CHECK_EQ(expand("gap", "4px"), "row-gap=4px;column-gap=4px");
    CHECK_EQ(expand("gap", "4px 8px"), "row-gap=4px;column-gap=8px");
    CHECK(expand("gap", "normal") != "<none>");
    CHECK_EQ(expand("gap", "auto"), "<none>");

    CHECK_EQ(expand("overflow", "hidden"), "overflow-x=hidden;overflow-y=hidden");
    CHECK_EQ(expand("overflow", "hidden auto"), "overflow-x=hidden;overflow-y=auto");
    CHECK_EQ(expand("overflow", "bogus"), "<none>");
    CHECK_EQ(expand("overscroll-behavior", "contain"),
             "overscroll-behavior-x=contain;overscroll-behavior-y=contain");

    // place-* is ALIGN first then JUSTIFY — the reverse of the x-then-y order
    // the other two-value shorthands use.
    CHECK_EQ(expand("place-items", "center start"),
             "align-items=center;justify-items=start");
    CHECK_EQ(expand("place-content", "center"),
             "align-content=center;justify-content=center");
    CHECK_EQ(expand("place-self", "end"), "align-self=end;justify-self=end");

    // outline mirrors the border triplet but its initial colour is `invert`.
    CHECK_EQ(expand("outline", "solid"),
             "outline-width=medium;outline-style=solid;outline-color=invert");
    CHECK_EQ(expand("outline", "2px dotted invert"),
             "outline-width=2px;outline-style=dotted;outline-color=invert");
    CHECK(expand("outline", "thick solid red") != "<none>");

    // Longhands and unknown properties are not shorthands at all, which is a
    // different answer from "expanded to nothing".
    CHECK_EQ(expand("color", "red"), "<not a shorthand>");
    CHECK_EQ(expand("margin-top", "1px"), "<not a shorthand>");
    CHECK(is_shorthand("margin") && is_shorthand("border") && is_shorthand("place-self"));
    CHECK(!is_shorthand("margin-top") && !is_shorthand("") && !is_shorthand("display"));
}

void test_substitution_defers_expansion() {
    // CSS Values L4 §6.2/§6.3: a value containing var(), attr() or env() cannot
    // be tokenised yet, so expansion waits until the cascade has substituted it.
    CHECK(contains_substitution("var(--x)"));
    CHECK(contains_substitution("1px var(--x) 3px"));
    CHECK(contains_substitution("attr(data-p)"));
    CHECK(contains_substitution("VAR(--x)"));
    CHECK(contains_substitution("1px env(safe-area-inset-top)"));
    // The '(' guard must not make a paren-free value look like a reference,
    // nor a similarly-named function.
    CHECK(!contains_substitution("1px 2px"));
    CHECK(!contains_substitution("calc(1px + 2px)"));
    CHECK(!contains_substitution(""));
    CHECK(!contains_substitution("variant"));
}

void test_shorthand_font() {
    // CSS Fonts L4 §4.4: the shorthand resets every longhand it covers, so
    // `font: bold 14px sans-serif` gives a 14px size AND a normal line-height.
    CHECK_EQ(expand("font", "bold 14px sans-serif"),
             "font-style=normal;font-variant=normal;font-weight=bold;font-stretch=normal;"
             "font-size=14px;line-height=normal;font-family=sans-serif");
    CHECK_EQ(expand("font", "italic small-caps 700 12px/1.5 \"Segoe UI\", Arial, sans-serif"),
             "font-style=italic;font-variant=small-caps;font-weight=700;font-stretch=normal;"
             "font-size=12px;line-height=1.5;font-family=\"Segoe UI\", Arial, sans-serif");
    // The size and the family are mandatory; a system font keyword is not
    // resolved and drops the declaration rather than half-applying it.
    CHECK_EQ(expand("font", "bold sans-serif"), "<none>");
    CHECK_EQ(expand("font", "14px"), "<none>");
    CHECK_EQ(expand("font", "menu"), "<none>");
    CHECK_EQ(expand("font", "inherit"),
             "font-style=inherit;font-variant=inherit;font-weight=inherit;font-stretch=inherit;"
             "font-size=inherit;line-height=inherit;font-family=inherit");
    CHECK(is_shorthand("font"));
}

// CSS Multi-column L1 3.3 `columns`. Multi-column layout reads column-count
// and column-width and works; the shorthand was never expanded, so `columns: 3`
// -- the form almost everybody writes -- laid out as a single column while
// `column-count: 3` laid out as three.
void test_shorthand_columns() {
    // An integer is the count, a length is the width, and the free slot takes
    // `auto`. Getting this backwards is the whole risk in the property.
    CHECK_EQ(expand("columns", "3"), "column-width=auto;column-count=3");
    CHECK_EQ(expand("columns", "12em"), "column-width=12em;column-count=auto");
    CHECK_EQ(expand("columns", "200px"), "column-width=200px;column-count=auto");

    // Both, in either order.
    CHECK_EQ(expand("columns", "3 12em"), "column-width=12em;column-count=3");
    CHECK_EQ(expand("columns", "12em 3"), "column-width=12em;column-count=3");

    // `auto` fills whichever slot is still free.
    CHECK_EQ(expand("columns", "auto"), "column-width=auto;column-count=auto");
    CHECK_EQ(expand("columns", "auto 3"), "column-width=auto;column-count=3");
    CHECK_EQ(expand("columns", "3 auto"), "column-width=auto;column-count=3");
    CHECK_EQ(expand("columns", "auto 12em"), "column-width=12em;column-count=auto");

    // A bare number with a unit must not be read as a count: `12em` is a
    // width, and the digit prefix is exactly what a looser check gets wrong.
    CHECK_EQ(expand("columns", "12em 4em"), "<none>");
    CHECK_EQ(expand("columns", "3 4"), "<none>");
    CHECK_EQ(expand("columns", "50%"), "<none>");
    CHECK_EQ(expand("columns", "3.5"), "<none>");
    CHECK_EQ(expand("columns", "wide"), "<none>");
    CHECK_EQ(expand("columns", "3 12em auto"), "<none>");

    CHECK(is_shorthand("columns"));
}

// CSS Flexbox L1 5.1 `flex-flow`. Unexpanded, `flex-flow: column wrap` set
// NEITHER longhand -- a column layout came out a row, which is not a subtle
// kind of wrong.
void test_shorthand_flex_flow() {
    // Both, in either order.
    CHECK_EQ(expand("flex-flow", "column wrap"), "flex-direction=column;flex-wrap=wrap");
    CHECK_EQ(expand("flex-flow", "wrap column"), "flex-direction=column;flex-wrap=wrap");

    // Either alone, with the other taking its initial value -- which is the
    // half a naive two-token split gets wrong.
    CHECK_EQ(expand("flex-flow", "column"), "flex-direction=column;flex-wrap=nowrap");
    CHECK_EQ(expand("flex-flow", "wrap"), "flex-direction=row;flex-wrap=wrap");
    CHECK_EQ(expand("flex-flow", "row-reverse"), "flex-direction=row-reverse;flex-wrap=nowrap");
    CHECK_EQ(expand("flex-flow", "wrap-reverse"), "flex-direction=row;flex-wrap=wrap-reverse");

    // A token belonging to neither drops the whole declaration rather than
    // setting half of it.
    CHECK_EQ(expand("flex-flow", "column 10px"), "<none>");
    CHECK_EQ(expand("flex-flow", "sideways"), "<none>");
    // And two of the same kind is not a valid pair either.
    CHECK_EQ(expand("flex-flow", "row column"), "<none>");
}

// CSS Text Decoration L4 2.5. `text-decoration: underline dotted red` is the
// natural way to write one, and without this expansion only the LINE arrived:
// every rule came out solid and in the text's own colour.
void test_shorthand_text_decoration() {
    // The three parts, in any order.
    CHECK_EQ(expand("text-decoration", "underline dotted red"),
             "text-decoration-line=underline;text-decoration-style=dotted;"
             "text-decoration-color=red;text-decoration-thickness=auto");
    CHECK_EQ(expand("text-decoration", "red dotted underline"),
             "text-decoration-line=underline;text-decoration-style=dotted;"
             "text-decoration-color=red;text-decoration-thickness=auto");

    // The parts left out take their initial values, which is what makes a
    // bare `text-decoration: underline` mean solid and currentcolor.
    CHECK_EQ(expand("text-decoration", "underline"),
             "text-decoration-line=underline;text-decoration-style=solid;"
             "text-decoration-color=currentcolor;text-decoration-thickness=auto");

    // The line part is itself a SET: two lines at once is one declaration.
    CHECK_EQ(expand("text-decoration", "underline overline"),
             "text-decoration-line=underline overline;text-decoration-style=solid;"
             "text-decoration-color=currentcolor;text-decoration-thickness=auto");

    // `none` cannot join that set -- it is the absence of one -- so it is
    // valid alone and invalid beside another line.
    CHECK_EQ(expand("text-decoration", "none"),
             "text-decoration-line=none;text-decoration-style=solid;"
             "text-decoration-color=currentcolor;text-decoration-thickness=auto");
    CHECK_EQ(expand("text-decoration", "none underline"), "<none>");
    CHECK_EQ(expand("text-decoration", "underline none"), "<none>");

    // A token belonging to none of the three drops the declaration rather
    // than setting part of it.
    CHECK_EQ(expand("text-decoration", "underline 4px solid 5px"), "<none>");
    CHECK_EQ(expand("text-decoration", "underline 4px"),
             "text-decoration-line=underline;text-decoration-style=solid;"
             "text-decoration-color=currentcolor;text-decoration-thickness=4px");
    // And a second of the same kind is not a valid pair.
    CHECK_EQ(expand("text-decoration", "dotted dashed"), "<none>");
}

// Expected values are Chrome's.
void test_shorthand_flex() {
    const std::pair<const char*, const char*> cases[] = {
        {"1", "1 1 0%"}, {"0", "0 1 0%"}, {"2 2", "2 2 0%"}, {"1 200px", "1 1 200px"}, {"2 3 0", "2 3 0"},
        {"none", "0 0 auto"}, {"initial", "initial initial initial"}, {"INHERIT", "INHERIT INHERIT INHERIT"},
        // Only a basis: it grows, unlike the longhand's initial 0.
        {"auto", "1 1 auto"}, {"200px", "1 1 200px"}, {"50%", "1 1 50%"}, {"0px", "1 1 0px"},
        {"10dvh", "1 1 10dvh"}, {"content", "1 1 content"}, {"fit-content", "1 1 fit-content"},
        {"calc(10px + 5%)", "1 1 calc(10px + 5%)"}, {"200px 2", "2 1 200px"}, {"auto 1 2", "1 2 auto"},
        {"1 1 max-content", "1 1 max-content"},
        // Neither number may be negative or stand on the other side of the basis.
        {"-1", ""}, {"1 -1", ""}, {"-5px", ""}, {"1 auto 2", ""}, {"1 200px 0", ""}, {"1 2 3", ""},
        {"auto auto", ""}, {"none 1", ""}, {"1 inherit", ""},
    };
    for (const auto& [value, expected] : cases) {
        std::vector<ShorthandLonghand> out;
        CHECK(expand_shorthand("flex", value, &out));
        std::string got;
        for (const ShorthandLonghand& lh : out) got += (got.empty() ? "" : " ") + lh.value;
        CHECK_EQ(std::string(value) + " = " + got, std::string(value) + " = " + expected);
    }
}

// A CSS-wide keyword alone is a value of every shorthand and goes to each
// property it sets. Among other values it makes the declaration invalid.
void test_shorthand_wide_keywords() {
    const std::pair<const char*, const char*> samples[] = {
        {"container", "card / size"}, {"margin", "1px"}, {"padding", "1px"}, {"scroll-padding", "1px"},
        {"scroll-margin", "1px"}, {"inset", "1px"}, {"margin-inline", "1px"}, {"margin-block", "1px"},
        {"padding-inline", "1px"}, {"padding-block", "1px"}, {"inset-inline", "1px"}, {"inset-block", "1px"},
        {"border", "1px solid red"}, {"border-top", "1px"}, {"border-right", "1px"}, {"border-bottom", "1px"},
        {"border-left", "1px"}, {"border-width", "1px"}, {"border-style", "solid"}, {"border-color", "red"},
        {"border-radius", "1px"}, {"column-rule", "1px solid red"}, {"text-decoration", "underline"},
        {"flex-flow", "row"}, {"columns", "2"}, {"flex", "1"}, {"background", "red"}, {"font", "12px serif"},
        {"gap", "1px"}, {"overflow", "hidden"}, {"overscroll-behavior", "none"}, {"place-items", "center"},
        {"place-content", "center"}, {"place-self", "center"}, {"transition", "opacity 1s"},
        {"animation", "spin 1s"}, {"outline", "1px solid red"},
    };
    for (const auto& [name, sample] : samples) {
        std::vector<ShorthandLonghand> sampled;
        CHECK(expand_shorthand(name, sample, &sampled));
        CHECK(!sampled.empty());
        for (const char* keyword : {"inherit", "initial", " unset ", "revert", "Revert-Layer"}) {
            std::string expected;
            for (const ShorthandLonghand& lh : sampled) {
                if (!expected.empty()) expected += ';';
                expected += std::string(lh.property) + "=" + tokens(keyword);
            }
            CHECK_EQ(expand(name, keyword), expected);
        }
        CHECK_EQ(expand(name, std::string(sample) + " inherit"), "<none>");
        CHECK_EQ(expand(name, std::string("inherit ") + sample), "<none>");
    }
}

// The units a longhand takes, a shorthand takes.
void test_shorthand_units() {
    CHECK_EQ(expand("inset", "10dvh"), "top=10dvh;right=10dvh;bottom=10dvh;left=10dvh");
    CHECK_EQ(expand("padding", "1lh 2RLH"),
             "padding-top=1lh;padding-right=2RLH;padding-bottom=1lh;padding-left=2RLH");
    CHECK_EQ(expand("gap", "1ic 2cap"), "row-gap=1ic;column-gap=2cap");
    CHECK_EQ(expand("border-width", "1px 5svw 2lvh 1dvw"),
             "border-top-width=1px;border-right-width=5svw;border-bottom-width=2lvh;border-left-width=1dvw");
    CHECK_EQ(expand("columns", "3 10lh"), "column-width=10lh;column-count=3");
    CHECK_EQ(expand("padding", "1foo"), "<none>");
}

// Every part of a layer, in any order, and what each layer leaves out. The
// answers are Chrome's.
void test_layer_shorthands() {
    const auto read = [](const char* name, const char* value) {
        std::vector<ShorthandLonghand> out;
        CHECK(expand_shorthand(name, value, &out));
        std::string text;
        const size_t prefix = std::string(name).size() + 1;
        for (const auto& part : out) text += (text.empty() ? "" : "; ") + std::string(part.property).substr(prefix) + ": " + std::string(part.value);
        return text;
    };
    CHECK_EQ(read("background", "red"), "color: red; image: none; position: 0% 0%; size: auto; repeat: repeat; "
             "origin: padding-box; clip: border-box; attachment: scroll");
    CHECK_EQ(read("background", "linear-gradient(red, blue) text"),
             "color: transparent; image: linear-gradient(red, blue); position: 0% 0%; size: auto; repeat: repeat; "
             "origin: padding-box; clip: text; attachment: scroll");
    CHECK_EQ(read("background", "url(a.png) content-box, red padding-box border-box"),
             "color: red; image: url(a.png), none; position: 0% 0%, 0% 0%; size: auto, auto; repeat: repeat, repeat; "
             "origin: content-box, padding-box; clip: content-box, border-box; attachment: scroll, scroll");
    CHECK_EQ(read("background", "border-box url(a.png) local text"),
             "color: transparent; image: url(a.png); position: 0% 0%; size: auto; repeat: repeat; "
             "origin: border-box; clip: text; attachment: local");
    CHECK_EQ(read("mask", "url(a.png) center/contain no-repeat"),
             "mode: match-source; image: url(a.png); position: center; size: contain; repeat: no-repeat; "
             "origin: border-box; clip: border-box; composite: add");
    CHECK_EQ(read("mask", "url(a.png) 10px 20% / 5px luminance, linear-gradient(red, blue) content-box add no-clip"),
             "mode: luminance, match-source; image: url(a.png), linear-gradient(red, blue); position: 10px 20%, 0% 0%; "
             "size: 5px, auto; repeat: repeat, repeat; origin: border-box, content-box; clip: border-box, no-clip; composite: add, add");
    std::vector<ShorthandLonghand> out;
    CHECK(!expand_shorthand("mask", "url(a.png) red", &out));
    CHECK(!expand_shorthand("background", "url(a.png) luminance", &out));
    CHECK(!expand_shorthand("background", "border-box padding-box content-box", &out));
}
