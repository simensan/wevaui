// @keyframes, end to end.
//
// The parser already kept these: a deferred at-rule preserves its prelude and
// its body, and a keyframes body IS a list of style rules whose selectors are
// offsets. So nothing had to change there -- this reads what was always sitting
// in the tree unread.
#include "check.h"
#include "weva/css_properties.h"
#include "weva/keyframes.h"
#include "weva_c.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace weva;

namespace {

bool near(double a, double b, double eps = 1e-4) { return std::fabs(a - b) < eps; }

std::map<std::string, KeyframeAnimation> parse(const char* css) {
    Stylesheet sheet;
    CssParseError err;
    CHECK(parse_stylesheet(css, false, &sheet, &err));
    std::map<std::string, KeyframeAnimation> out;
    collect_keyframes(sheet, &out);
    return out;
}

weva_config config() {
    weva_config c{};
    c.viewport_width = 400;
    c.viewport_height = 300;
    c.use_user_agent_stylesheet = 1;
    return c;
}

struct Doc {
    weva_document_t d = nullptr;
    Doc(const char* css, const char* html) {
        weva_config c = config();
        d = weva_document_create(&c);
        weva_document_add_css(d, css, std::strlen(css));
        weva_document_load_html(d, html, std::strlen(html));
        weva_document_update(d, 0);
    }
    ~Doc() { weva_document_destroy(d); }
    Doc(const Doc&) = delete;
    Doc& operator=(const Doc&) = delete;

    double width() {
        double x = 0, y = 0, w = 0, h = 0;
        weva_element_bounds(d, weva_document_query(d, "#a"), &x, &y, &w, &h);
        return w;
    }
};

std::string computed(weva_document_t d, const char* selector, const char* property) {
    char text[512];
    weva_element_computed_style(d, weva_document_query(d, selector), property, text, sizeof(text));
    return text;
}

// The numbers in a value, so `rgba(50, 0, 0, 1)` can be stated as "50 0 0 1".
std::vector<double> numbers(const std::string& text) {
    std::vector<double> out;
    for (const char* at = text.c_str(); *at;) {
        char* end = nullptr;
        const double value = std::strtod(at, &end);
        if (end == at) { ++at; continue; }
        out.push_back(value);
        at = end;
    }
    return out;
}

const char* kHtml = "<div id=a>x</div>";

}   // namespace

void test_keyframes_parsing() {
    for (int prefix_count : {8, 16}) {
        std::string names;
        for (int i = 0; i < prefix_count; ++i) names += "none,";
        names += "pulse";
        const std::string css = "#a{width:20px;animation-name:" + names +
            ";animation-duration:2s;animation-timing-function:linear;animation-fill-mode:forwards}"
            "@keyframes pulse{from{width:100px}to{width:300px}}";
        Doc doc(css.c_str(), kHtml);
        const auto element = weva_document_query(doc.d, "#a");
        CHECK(weva_document_update(doc.d, .5) == WEVA_OK);
        CHECK(near(doc.width(), 150));
        CHECK(weva_element_set_style(doc.d, element, "animation-play-state", "paused") == WEVA_OK);
        CHECK(weva_document_update(doc.d, .5) == WEVA_OK);
        CHECK(near(doc.width(), 150));
        CHECK(weva_element_set_style(doc.d, element, "animation-name", "pulse") == WEVA_OK);
        CHECK(weva_document_update(doc.d, 0) == WEVA_OK);
        CHECK(near(doc.width(), 150));
        CHECK(weva_element_set_style(doc.d, element, "animation-play-state", "running") == WEVA_OK);
        CHECK(weva_document_update(doc.d, .5) == WEVA_OK);
        CHECK(near(doc.width(), 200));
        CHECK(weva_element_set_style(doc.d, element, "animation-name", "none") == WEVA_OK);
        CHECK(weva_document_update(doc.d, 0) == WEVA_OK);
        CHECK(near(doc.width(), 20));
        CHECK(weva_document_is_animating(doc.d) == 0);
    }
    {
        Doc doc("#a{animation:pulse 2s linear infinite,cover 2s linear infinite}"
                "@keyframes pulse{from{width:100px}to{width:200px}}"
                "@keyframes cover{from{width:300px}to{width:300px}}", kHtml);
        const auto draw_serial = weva_document_draw_serial(doc.d);
        for (int frame = 0; frame < 10; ++frame) {
            CHECK(weva_document_update(doc.d, .01) == WEVA_OK);
            CHECK(near(doc.width(), 300));
            CHECK(weva_document_draw_serial(doc.d) == draw_serial);
        }
    }
    for (bool shared_property : {false, true}) {
        for (bool delayed : {false, true}) {
            const std::string css = std::string("#a{width:20px;height:40px;animation:"
                "pulse 2s linear infinite,flash .25s linear ") + (delayed ? ".5s" : "0s") +
                "}@keyframes pulse{from{width:100px}to{width:200px}}"
                "@keyframes flash{from{" + (shared_property ? "width" : "height") +
                ":300px}to{" + (shared_property ? "width" : "height") + ":400px}}"
                "@keyframes steady{from{opacity:.5}to{opacity:.5}}";
            Doc doc(css.c_str(), kHtml);
            CHECK(weva_document_update(doc.d, .25) == WEVA_OK);
            CHECK(near(doc.width(), 112.5));
            CHECK(weva_document_update(doc.d, .35) == WEVA_OK);
            CHECK(near(doc.width(), shared_property && delayed ? 340 : 130));
            CHECK(weva_document_update(doc.d, .4) == WEVA_OK);
            CHECK(near(doc.width(), 150));
            CHECK(weva_element_set_style(doc.d, weva_document_query(doc.d, "#a"),
                                         "animation-name", "steady") == WEVA_OK);
            CHECK(weva_document_update(doc.d, 0) == WEVA_OK);
            CHECK(near(doc.width(), 20));
        }
    }
    {
        struct EndpointCase { const char* css; double before; double after; };
        const EndpointCase cases[] = {
#include "animation_endpoint_cases.inc"
        };
        for (const auto& row : cases) {
            Doc doc(row.css, kHtml);
            CHECK(near(doc.width(), row.before));
            CHECK(weva_element_set_style(doc.d, weva_document_query(doc.d, "#a"),
                                         "animation-play-state", "running") == WEVA_OK);
            CHECK(weva_document_update(doc.d, 10) == WEVA_OK);
            if (!near(doc.width(), row.after)) {
                std::fprintf(stderr, "Endpoint %s expected %g got %g\n", row.css, row.after, doc.width());
            }
            CHECK(near(doc.width(), row.after));
        }
    }
    for (const char* properties : {"opacity,height,width", "width,width,height,width"}) {
        const std::string css = std::string("#a{width:100px;transition-property:") +
            properties + ";transition-duration:2s,4s;transition-timing-function:linear}";
        Doc doc(css.c_str(), kHtml);
        CHECK(weva_element_set_style(doc.d, weva_document_query(doc.d, "#a"),
                                     "width", "200px") == WEVA_OK);
        CHECK(weva_document_update(doc.d, 0) == WEVA_OK);
        CHECK(weva_document_update(doc.d, 0.5) == WEVA_OK);
        CHECK(near(doc.width(), properties[0] == 'o' ? 125 : 112.5));
    }
    {
        // Short longhand lists repeat from the beginning, rather than holding
        // their last entry. The third effect therefore uses a two-second cycle.
        Doc doc("#a{width:20px;animation-name:steady,steady,pulse;"
                "animation-duration:2s,4s;animation-timing-function:linear;"
                "animation-iteration-count:infinite}"
                "@keyframes steady{from{opacity:0.5}to{opacity:0.5}}"
                "@keyframes pulse{from{width:100px}to{width:200px}}", kHtml);
        CHECK(weva_document_update(doc.d, 0.5) == WEVA_OK);
        CHECK(near(doc.width(), 125));
    }
    {
        Doc doc("#a{width:20px;animation:pulse 2s linear infinite paused}"
                "@keyframes pulse{from{width:100px}to{width:200px}}", kHtml);
        CHECK(weva_document_update(doc.d, 0.5) == WEVA_OK);
        CHECK(near(doc.width(), 100));
        CHECK(weva_document_is_animating(doc.d) == 0);
        const auto element = weva_document_query(doc.d, "#a");
        CHECK(weva_element_set_style(doc.d, element, "animation-play-state", "running") == WEVA_OK);
        CHECK(weva_document_update(doc.d, 0.5) == WEVA_OK);
        CHECK(near(doc.width(), 125));
        CHECK(weva_element_set_style(doc.d, element, "animation-play-state", "paused") == WEVA_OK);
        CHECK(weva_document_update(doc.d, 1) == WEVA_OK);
        CHECK(near(doc.width(), 125));
        CHECK(weva_document_is_animating(doc.d) == 0);
        CHECK(weva_element_set_style(doc.d, element, "animation-play-state", "running") == WEVA_OK);
        CHECK(weva_document_update(doc.d, 0.5) == WEVA_OK);
        CHECK(near(doc.width(), 150));
    }
    {
        Doc doc("#a{width:20px;animation:pulse 2s linear 0.5s infinite}"
                "@keyframes pulse{from{width:100px}to{width:200px}}", kHtml);
        CHECK(near(doc.width(), 20));
        CHECK(weva_document_is_animating(doc.d) != 0);
        CHECK(weva_document_update(doc.d, 0.25) == WEVA_OK);
        CHECK(near(doc.width(), 20));
        CHECK(weva_document_is_animating(doc.d) != 0);
        CHECK(weva_document_update(doc.d, 0.5) == WEVA_OK);
        CHECK(near(doc.width(), 112.5));
    }
    for (bool background_animation : {false, true}) {
        const std::string css = std::string("#a{width:20px;animation:pulse 2s linear infinite") +
            (background_animation ? ",steady 2s linear infinite" : "") +
            "}@keyframes steady{from{opacity:0.5}to{opacity:0.5}}"
            "@media(min-width:600px){@keyframes pulse{from{width:100px}to{width:200px}}}";
        Doc doc(css.c_str(), kHtml);
        CHECK(weva_document_update(doc.d, 5) == WEVA_OK);
        CHECK(near(doc.width(), 20));
        weva_document_set_viewport(doc.d, 800, 300);
        CHECK(weva_document_update(doc.d, 0) == WEVA_OK);
        CHECK(near(doc.width(), 100));
        CHECK(weva_document_update(doc.d, 0.5) == WEVA_OK);
        CHECK(near(doc.width(), 125));
        weva_document_set_viewport(doc.d, 400, 300);
        CHECK(weva_document_update(doc.d, 2) == WEVA_OK);
        CHECK(near(doc.width(), 20));
        weva_document_set_viewport(doc.d, 800, 300);
        CHECK(weva_document_update(doc.d, 0) == WEVA_OK);
        CHECK(near(doc.width(), 100));
    }
    const std::string pulse = "@keyframes pulse{from{width:100px}to{width:100px}}";
    {
        Doc doc("#a{width:20px;animation:pulse 2s linear infinite,steady 2s linear infinite}"
                "@keyframes pulse{from{width:100px}to{width:200px}}"
                "@keyframes replacement{from{width:100px}to{width:200px}}"
                "@keyframes steady{from{opacity:0.5}to{opacity:0.5}}", kHtml);
        CHECK(weva_document_update(doc.d, 0.5) == WEVA_OK);
        CHECK(near(doc.width(), 125));
        const auto element = weva_document_query(doc.d, "#a");
        const auto names = [&](const char* value, double expected) {
            CHECK(weva_element_set_style(doc.d, element, "animation-name", value) == WEVA_OK);
            CHECK(weva_document_update(doc.d, 0) == WEVA_OK);
            CHECK(near(doc.width(), expected));
        };
        names("steady, pulse", 125);
        names("pulse, pulse", 100);
        names("pulse", 125);
        names("replacement", 100);
        names("none, pulse", 100);
    }
    struct ConditionalCase { std::string css; double narrow; double wide; };
    for (const auto& test : std::vector<ConditionalCase>{
        {"@media(min-width:600px){" + pulse + "}", 20, 100},
        {"@supports(display:block){" + pulse + "}", 100, 100},
        {"@supports(display:made-up){" + pulse + "}", 20, 20},
        {"@supports(display:block){@media(min-width:600px){" + pulse + "}}", 20, 100},
        {"@unknown{" + pulse + "}", 20, 20},
        {"@layer theme{" + pulse + "}", 100, 100},
        {"@keyframes pulse{from{width:80px}to{width:80px}}@layer theme{" + pulse + "}", 80, 80},
        {"@layer first,last;@layer last{" + pulse + "}@layer first{@keyframes pulse{from{width:80px}to{width:80px}}}", 100, 100},
        {"@keyframes pulse{from{width:80px}to{width:80px}}@media(min-width:600px){" + pulse + "}", 80, 100},
        {"@layer outer{" + pulse + "@layer inner{@keyframes pulse{from{width:80px}to{width:80px}}}}", 100, 100},
        {"@layer outer{@layer inner{@keyframes pulse{from{width:80px}to{width:80px}}}" + pulse + "}", 100, 100},
        {"@layer first,last;@layer last{" + pulse + "}@layer first.inner{@keyframes pulse{from{width:80px}to{width:80px}}}", 100, 100},
        {"@layer outer{@layer first,last;@layer last{" + pulse + "}@layer first{@keyframes pulse{from{width:80px}to{width:80px}}}}", 100, 100},
        {"@layer first.inner{@keyframes pulse{from{width:80px}to{width:80px}}}@layer last{" + pulse + "}@layer first.other{@keyframes pulse{from{width:60px}to{width:60px}}}", 100, 100},
        {"@layer outer.inner{@keyframes pulse{from{width:80px}to{width:80px}}}@layer outer.inner{" + pulse + "}", 100, 100}
    }) {
        const auto css = "#a{width:20px;animation:pulse 1s linear infinite}" + test.css;
        Doc doc(css.c_str(), kHtml);
        CHECK(near(doc.width(), test.narrow));
        weva_document_set_viewport(doc.d, 800, 300);
        CHECK(weva_document_update(doc.d, 0) == WEVA_OK);
        CHECK(near(doc.width(), test.wide));
        weva_document_set_viewport(doc.d, 400, 300);
        CHECK(weva_document_update(doc.d, 0) == WEVA_OK);
        CHECK(near(doc.width(), test.narrow));
    }
    {
        const auto k = parse("@keyframes pulse { from { opacity: 1 } to { opacity: 0 } }");
        CHECK(k.size() == 1);
        CHECK(k.count("pulse") == 1);
        const KeyframeAnimation& a = k.at("pulse");
        CHECK(a.frames.size() == 2);
        CHECK(near(a.frames[0].offset, 0.0));
        CHECK(near(a.frames[1].offset, 1.0));
        CHECK(a.properties.size() == 1 && a.properties[0] == CssPropertyRegistry::instance().id_of("opacity"));
    }
    {
        // Percentages, and one rule stating several offsets at once -- which is
        // how a loop says its two ends agree.
        const auto k = parse("@keyframes hum { 0%, 100% { width: 10px } 50% { width: 30px } }");
        const KeyframeAnimation& a = k.at("hum");
        CHECK(a.frames.size() == 3);
        // Sorted, so a lookup is a walk.
        CHECK(near(a.frames[0].offset, 0.0));
        CHECK(near(a.frames[1].offset, 0.5));
        CHECK(near(a.frames[2].offset, 1.0));
    }
    {
        // A later definition of a name replaces the earlier one whole.
        const auto k = parse("@keyframes x { from { width: 1px } }"
                             "@keyframes x { from { width: 2px } to { width: 9px } }");
        CHECK(k.size() == 1);
        CHECK(k.at("x").frames.size() == 2);
    }
    {
        const auto k = parse("@keyframes empty { }  @media screen { }  .a { color: red }");
        CHECK(k.empty());
    }
}

void test_keyframe_sampling() {
    const auto k = parse("@keyframes hum { 0% { width: 0px } 50% { width: 100px }"
                         "                 100% { width: 0px } }");
    const KeyframeAnimation& a = k.at("hum");
    std::string v;
    const auto at = [&v](const KeyframeAnimation& animation, const char* property, double t) {
        return keyframe_value_at(animation, CssPropertyRegistry::instance().id_of(property), t, Easing{}, "", &v);
    };
    CHECK(at(a, "width", 0.0) && v == "0px");
    CHECK(at(a, "width", 0.25) && v == "50px");
    CHECK(at(a, "width", 0.5) && v == "100px");
    CHECK(at(a, "width", 0.75) && v == "50px");
    CHECK(at(a, "width", 1.0) && v == "0px");
    // A property no frame mentions is not this animation's business.
    CHECK(!at(a, "height", 0.5));

    // A frame that does not mention the property does not bound it: opacity is
    // interpolated across the whole run even though the middle frame is silent
    // about it. That is what lets frames set different properties.
    const auto p = parse("@keyframes mixed { 0% { opacity: 0 } 50% { width: 5px }"
                         "                   100% { opacity: 1 } }");
    CHECK(at(p.at("mixed"), "opacity", 0.5) && v == "0.5");
}

// The expected values are Chrome's computed style at the same currentTime.
// It rounds lengths to 1/64 px.
void test_keyframes_match_chrome() {
    struct Sample { double time; const char* numbers; };
    struct Case { const char* css; const char* property; std::vector<Sample> samples; };
    const std::vector<Case> cases = {
        // Easing runs between two frames, not over the whole iteration.
        {"#a{animation:k 1s ease-in-out}@keyframes k{from{opacity:.4}50%{opacity:1}to{opacity:.4}}", "opacity",
         {{.125, ".4775"}, {.25, ".7"}, {.5, "1"}, {.75, ".7"}}},
        {"#a{animation:k 1s linear}@keyframes k{0%{width:0px;animation-timing-function:ease-in}"
         "50%{width:100px;animation-timing-function:steps(2)}100%{width:200px}}", "width",
         {{.25, "31.531"}, {.6, "100"}, {.8, "150"}}},
        {"#a{animation:k 1s ease-in reverse}@keyframes k{0%{width:0px}50%{width:100px}100%{width:400px}}", "width",
         {{.25, "194.594"}, {.6, "69.156"}, {.8, "21.484"}}},
        // ... and it is the easing of a frame that sets the property.
        {"#a{animation:k 1s linear}@keyframes k{0%{width:0px;animation-timing-function:ease-in}"
         "50%{color:red;animation-timing-function:step-end}100%{width:200px}}", "width",
         {{.25, "18.688"}, {.6, "85.813"}, {.8, "138.312"}}},
        // A missing first or last frame is the element's own value.
        {"#a{animation:k 1s linear}@keyframes k{from{opacity:0}}", "opacity", {{0, "0"}, {.5, ".5"}, {.75, ".75"}}},
        {"#a{animation:k 1s linear}@keyframes k{to{opacity:0}}", "opacity", {{0, "1"}, {.5, ".5"}, {.75, ".25"}}},
        {"#a{width:100px;animation:k 1s linear}@keyframes k{50%{width:200px}}", "width",
         {{.25, "150"}, {.5, "200"}, {.75, "150"}}},
        // Below the last animation in the list lies the one before it.
        {"#a{width:100px;animation:j 1s linear,k 1s linear}@keyframes j{from{width:300px}to{width:300px}}"
         "@keyframes k{to{width:200px}}", "width", {{.5, "250"}}},
        // The last of two equal declarations or offsets counts.
        {"#a{animation:k 1s linear}@keyframes k{from{width:10px;width:100px}to{width:50px;width:200px}}", "width",
         {{.5, "150"}}},
        {"#a{animation:k 1s linear}@keyframes k{0%{width:10px}0%{width:100px}100%{width:20px}100%{width:200px}}", "width",
         {{0, "100"}, {.5, "150"}}},
        {"#a{animation:k 1s linear}@keyframes k{0%{width:100px}0%{height:3px}100%{width:200px}}", "width",
         {{.5, "150"}}},
        {"#a{width:20px;animation:k 1s linear}@keyframes k{from{width:100px!important}to{width:200px}}", "width",
         {{.5, "110"}}},
        // Shorthands.
        {"#a{animation:k 1s linear}@keyframes k{from{margin:0px 10px}to{margin:20px 30px}}", "margin-left", {{.5, "20"}}},
        {"#a{animation:k 1s linear}@keyframes k{from{margin:0px;margin-left:10px}to{margin:20px;margin-left:30px}}",
         "margin-left", {{.5, "20"}}},
        {"#a{animation:k 1s linear}@keyframes k{from{margin-left:10px;margin:0px}to{margin-left:30px;margin:20px}}",
         "margin-left", {{.5, "10"}}},
        {"#a{border:1px solid;animation:k 1s linear}@keyframes k{from{border-color:rgb(0,0,0)}to{border-color:rgb(100,0,0)}}",
         "border-left-color", {{.5, "50 0 0 1"}}},
        {"#a{position:absolute;animation:k 1s linear}@keyframes k{from{inset:0px}to{inset:20px}}", "left", {{.5, "10"}}},
        // Values that depend on the element.
        {"#p{--c:rgb(0,0,255)}#a{background:rgb(0,0,0);animation:k 1s linear}@keyframes k{50%{background:var(--c)}}",
         "background-color", {{.25, "0 0 128 1"}, {.5, "0 0 255 1"}, {.75, "0 0 128 1"}}},
        {"#p{--c:rgb(0,0,255)}#a{animation:k 1s linear}@keyframes k{0%,100%{box-shadow:0px 0px 14px var(--c)}"
         "50%{box-shadow:0px 0px 4px var(--c)}}", "box-shadow", {{.25, "0 0 9 0 0 255"}}},
        {"#p{--e:4px}#a{animation:k 1s linear}@keyframes k{from{margin:0px var(--e)}to{margin:0px 10px}}",
         "margin-right", {{.5, "7"}}},
        {"#a{animation:k 1s linear}@keyframes k{from{width:attr(data-w px)}to{width:200px}}", "width", {{.5, "125"}}},
        {"#a{width:20px;animation:k 1s linear}@keyframes k{from{width:var(--none)}to{width:200px}}", "width",
         {{.25, ""}, {.5, "200"}}},
        {"#p{color:rgb(0,0,0)}#a{color:red;animation:k 1s linear}@keyframes k{from{color:inherit}to{color:rgb(100,0,0)}}",
         "color", {{.5, "50 0 0 1"}}},
        {"@property --r{syntax:'<length>';inherits:false;initial-value:5px}"
         "#a{--r:9px;animation:k 1s linear}@keyframes k{from{width:var(--r)}to{width:19px}}", "width", {{.5, "14"}}},
        {"#a{animation:k 1s linear}@keyframes k{from{margin-inline-start:0px}to{margin-inline-start:20px}}",
         "margin-left", {{.5, "10"}}},
        {"#a{direction:rtl;animation:k 1s linear}@keyframes k{from{margin-inline-start:0px}to{margin-inline-start:20px}}",
         "margin-right", {{.5, "10"}}},
        // A bare 0 is a length or a percentage where the other side is one,
        // and a number of its own in the few properties that take both.
        {"#a{animation:k 1s linear}@keyframes k{from{width:0}to{width:200px}}", "width", {{.25, "50"}, {.5, "100"}}},
        {"#a{animation:k 1s linear}@keyframes k{from{width:200px}to{width:0}}", "width", {{.25, "150"}}},
        {"#a{animation:k 1s linear}@keyframes k{from{width:0}to{width:50%}}", "width", {{.25, "12.5"}}},
        {"#a{animation:k 1s linear}@keyframes k{from{gap:0}to{gap:8px}}", "column-gap", {{.25, "2"}}},
        {"#a{animation:k 1s linear}@keyframes k{from{box-shadow:0 0 0 0 rgb(255,0,0)}to{box-shadow:0 0 8px 2px rgb(255,0,0)}}",
         "box-shadow", {{.25, "0 0 2 .5 255 0 0"}}},
        {"#a{animation:k 1s linear}@keyframes k{from{line-height:0}to{line-height:20px}}", "line-height",
         {{.25, "0"}, {.5, "20"}}},
        {"#a{animation:k 1s linear}@keyframes k{from{tab-size:0}to{tab-size:20px}}", "tab-size",
         {{.25, "0"}, {.5, "20"}}},
    };
    for (const Case& test : cases) {
        Doc doc(test.css, "<div id=p><div id=a data-w=50>x</div></div>");
        double now = 0;
        for (const Sample& sample : test.samples) {
            weva_document_update(doc.d, sample.time - now);
            now = sample.time;
            const std::string shown = computed(doc.d, "#a", test.property);
            const auto got = numbers(shown), want = numbers(sample.numbers);
            const bool same = got.size() == want.size() &&
                std::equal(got.begin(), got.end(), want.begin(), [](double a, double b) { return near(a, b, 1.0 / 60); });
            CHECK(same);
            if (!same) std::printf("     %s\n     at %g: got %s, Chrome %s\n", test.css, now, shown.c_str(), sample.numbers);
        }
    }
}

// What a frame takes from the element follows it while the animation runs.
void test_keyframes_follow_the_element() {
    Doc doc("#p{--w:100px}#a{height:50px}#a.on{height:150px;animation:k 1s linear}"
            "@keyframes k{from{width:var(--w);margin-left:attr(data-m px)}to{width:300px;margin-left:0px}50%{height:250px}}",
            "<div id=p><div id=a class=on data-m=40>x</div></div>");
    const auto style = [&](const char* property) { return computed(doc.d, "#a", property); };
    weva_document_update(doc.d, .25);
    CHECK_EQ(style("width"), "150px");
    CHECK_EQ(style("margin-left"), "30px");
    CHECK_EQ(style("height"), "200px");
    weva_element_set_style(doc.d, weva_document_query(doc.d, "#p"), "--w", "200px");
    weva_element_set_attribute(doc.d, weva_document_query(doc.d, "#a"), "data-m", "80");
    weva_document_update(doc.d, 0);
    CHECK_EQ(style("width"), "225px");
    CHECK_EQ(style("margin-left"), "60px");
    weva_element_set_style(doc.d, weva_document_query(doc.d, "#a"), "height", "50px");
    weva_document_update(doc.d, 0);
    CHECK_EQ(style("height"), "150px");
    // And everything goes back when it ends.
    weva_document_update(doc.d, 1);
    CHECK_EQ(style("width"), "auto");
    CHECK_EQ(style("height"), "50px");
}

void test_keyframes_run() {
    // Closing an element or its panel cancels clocks; reopening starts fresh.
    for (const char* target : {"#a", "#panel"}) {
        Doc doc("@keyframes grow { from { width:100px } to { width:300px } }"
                "#a { width:20px; height:20px; animation:grow 1s linear infinite }",
                "<div id=panel><div id=a>x</div></div>");
        const auto panel = weva_document_query(doc.d, target);
        weva_document_update(doc.d, 0.5);
        CHECK(near(doc.width(), 200));
        CHECK(weva_element_set_style(doc.d, panel, "display", "none") == WEVA_OK);
        weva_document_update(doc.d, 0);
        CHECK(weva_document_is_animating(doc.d) == 0);
        const auto hidden_serial = weva_document_draw_serial(doc.d);
        weva_document_update(doc.d, 0.25);
        CHECK(weva_document_is_animating(doc.d) == 0);
        CHECK(weva_document_draw_serial(doc.d) == hidden_serial);
        CHECK(weva_element_set_style(doc.d, panel, "display", "block") == WEVA_OK);
        weva_document_update(doc.d, 0);
        CHECK(near(doc.width(), 100));
        CHECK(weva_document_is_animating(doc.d) == 1);
        weva_document_update(doc.d, 0.25);
        CHECK(near(doc.width(), 150));
    }
    for (const char* display : {"none", "block"}) {
        const std::string html = std::string("<div style='visibility:hidden;display:") +
            display + "'><div id=a>x</div></div>";
        Doc doc("@keyframes grow { from { width:100px } to { width:300px } }"
                "#a { width:20px; height:20px; animation:grow 1s linear infinite }",
                html.c_str());
        const bool displayed = std::strcmp(display, "block") == 0;
        CHECK(weva_document_is_animating(doc.d) == (displayed ? 1 : 0));
        weva_document_update(doc.d, 0.5);
        CHECK(weva_document_is_animating(doc.d) == (displayed ? 1 : 0));
        if (displayed) CHECK(near(doc.width(), 200));
    }
    // ---- a linear loop, sampled through one cycle
    {
        Doc doc("html, body { margin: 0 }"
                "@keyframes grow { from { width: 100px } to { width: 300px } }"
                "#a { width: 100px; height: 40px; background: #222;"
                "     animation: grow 1s linear infinite }",
                kHtml);
        CHECK(doc.width() == 100);
        weva_document_update(doc.d, 0.5);
        const double mid = doc.width();
        CHECK(mid > 190 && mid < 210);
        // Past the end of a cycle it wraps, because the count is infinite.
        weva_document_update(doc.d, 0.75);
        const double wrapped = doc.width();
        CHECK(wrapped > 140 && wrapped < 160);
        CHECK(weva_document_is_animating(doc.d) == 1);
    }

    // ---- a single iteration stops, and without a fill mode snaps back
    {
        Doc doc("html, body { margin: 0 }"
                "@keyframes grow { from { width: 100px } to { width: 300px } }"
                "#a { width: 100px; height: 40px; background: #222;"
                "     animation: grow 1s linear }",
                kHtml);
        weva_document_update(doc.d, 0.5);
        CHECK(doc.width() > 190 && doc.width() < 210);
        weva_document_update(doc.d, 1.0);
        // The cascaded value is 100px, and nothing holds the end.
        CHECK(doc.width() == 100);
        CHECK(weva_document_is_animating(doc.d) == 0);
    }

    // ---- `forwards` holds the last frame
    {
        Doc doc("html, body { margin: 0 }"
                "@keyframes grow { from { width: 100px } to { width: 300px } }"
                "#a { width: 100px; height: 40px; background: #222;"
                "     animation: grow 1s linear forwards }",
                kHtml);
        weva_document_update(doc.d, 2.0);
        CHECK(doc.width() == 300);
    }

    // ---- a delay holds the start, and `backwards` shows the first frame
    //      during it rather than the cascaded value
    {
        Doc doc("html, body { margin: 0 }"
                "@keyframes grow { from { width: 220px } to { width: 300px } }"
                "#a { width: 100px; height: 40px; background: #222;"
                "     animation: grow 1s linear 1s backwards }",
                kHtml);
        weva_document_update(doc.d, 0.5);
        CHECK(doc.width() == 220);      // waiting, but showing frame zero
    }

    // ---- `alternate` runs the second cycle backwards
    {
        Doc doc("html, body { margin: 0 }"
                "@keyframes grow { from { width: 100px } to { width: 300px } }"
                "#a { width: 100px; height: 40px; background: #222;"
                "     animation: grow 1s linear infinite alternate }",
                kHtml);
        weva_document_update(doc.d, 0.5);
        const double first = doc.width();
        CHECK(first > 190 && first < 210);
        // 1.5s in: half through the SECOND cycle, which runs backwards, so it
        // is at the same place -- and 1.75s must be smaller, not larger.
        weva_document_update(doc.d, 1.25);
        const double second = doc.width();
        CHECK(second > 140 && second < 160);
    }

    // ---- an animation beats a transition on the same property
    {
        Doc doc("html, body { margin: 0 }"
                "@keyframes grow { from { width: 100px } to { width: 300px } }"
                "#a { width: 100px; height: 40px; background: #222;"
                "     transition: width 10s linear;"
                "     animation: grow 1s linear forwards }",
                kHtml);
        weva_document_update(doc.d, 1.0);
        // The transition would still be at the very start of a ten-second run;
        // the animation is done. CSS Cascade L5 §6.1 puts animations above.
        CHECK(doc.width() == 300);
    }

    // ---- a name that matches no @keyframes does nothing at all
    {
        Doc doc("html, body { margin: 0 }"
                "#a { width: 100px; height: 40px; background: #222;"
                "     animation: nosuch 1s linear infinite }",
                kHtml);
        weva_document_update(doc.d, 0.5);
        CHECK(doc.width() == 100);
        CHECK(weva_document_is_animating(doc.d) == 0);
    }

    // ---- a document with no animation stays free
    {
        Doc doc("html, body { margin: 0 }"
                "#a { width: 100px; height: 40px; background: #222 }",
                kHtml);
        size_t before = 0;
        weva_document_draws(doc.d, &before);
        weva_document_update(doc.d, 1.0);
        weva_document_update(doc.d, 1.0);
        size_t after = 0;
        weva_document_draws(doc.d, &after);
        CHECK(before == after);
        CHECK(weva_document_is_animating(doc.d) == 0);
    }
}
