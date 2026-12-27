#include "check.h"
#include "weva/animation.h"
#include "weva/computed_style.h"
#include "weva/css_properties.h"
#include "weva/css_value.h"
#include "weva/paint.h"
#include "weva/shorthand.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using namespace weva;

namespace {

bool near(double a, double b, double eps = 1e-4) { return std::fabs(a - b) < eps; }

std::string mix(const char* from, const char* to, double t) {
    std::string out;
    CHECK(interpolate_css(from, to, t, &out));
    return out;
}

struct InterpolationCase { const char *property, *from, *to, *quarter, *three_quarters; };
#include "interpolation_cases.inc"

LayoutContext chrome_window() {
    LayoutContext ctx;
    ctx.viewport_width_px = 400;
    ctx.viewport_height_px = 300;
    return ctx;
}

std::string at(const InterpolationCase& c, double t) {
    std::string out;
    CHECK(interpolate_property(CssPropertyRegistry::instance().id_of(c.property), c.from, c.to, t, &out, "#080"));
    return out;
}

// The words and numbers of a value in a fixed order, so that calc(1% + 2px)
// is calc(2px + 1%), a colour is one however it is written and 0% is 0px.
std::vector<std::string> parts_of(std::string text) {
    std::vector<std::string> out;
    for (size_t i; (i = text.find("rgb")) != std::string::npos;) {
        const size_t end = text.find(')', i) + 1;
        CssParseError error;
        const CssValuePtr v = parse_css_value(text.substr(i, end - i), &error);
        CHECK(v && v->kind() == CssValueKind::Color);
        if (v) {
            const auto& c = static_cast<const CssColor&>(*v);
            char name[48];
            std::snprintf(name, sizeof(name), "color:%d,%d,%d,%.2f", static_cast<int>(c.r), static_cast<int>(c.g),
                          static_cast<int>(c.b), c.a);
            out.push_back(name);
        }
        text.erase(i, end - i);
    }
    for (size_t i = 0; i < text.size();) {
        const auto part = [&](size_t j) {
            return std::isalnum(static_cast<unsigned char>(text[j])) || text[j] == '.' || text[j] == '%' || text[j] == '-'; };
        if (!part(i)) { ++i; continue; }
        size_t end = i;
        while (end < text.size() && part(end)) ++end;
        const std::string word = text.substr(i, end - i);
        i = end;
        if (word == "red") { out.push_back("color:255,0,0,1.00"); continue; }
        char* unit = nullptr;
        const double v = std::strtod(word.c_str(), &unit);
        char number[48];
        std::snprintf(number, sizeof(number), "%.2f%s", v, unit);
        if (unit == word.c_str()) { if (word != "calc") out.push_back(word); }
        else if (std::fabs(v) >= 0.005) out.push_back(number);
    }
    std::sort(out.begin(), out.end());
    return out;
}

}   // namespace

void test_interpolation_matches_chrome() {
    const LayoutContext ctx = chrome_window();
    const int transform = CssPropertyRegistry::instance().id_of("transform");
    for (const InterpolationCase& c : kTransforms) {
        for (const double t : {0.25, 0.75}) {
            double want[6];
            CHECK(std::sscanf(t < 0.5 ? c.quarter : c.three_quarters, "matrix(%lf, %lf, %lf, %lf, %lf, %lf)", &want[0],
                              &want[1], &want[2], &want[3], &want[4], &want[5]) == 6);
            ComputedStyle style;
            const std::string value = at(c, t);
            style.set(transform, value);
            style.set(CssPropertyRegistry::instance().id_of("transform-origin"), "0 0");
            Transform2D m;
            const bool any = resolve_transform(&style, ctx, 16, 100, 50, &m);
            const double got[6] = {m.a, m.b, m.c, m.d, m.tx, m.ty};
            const bool same = any && std::equal(got, got + 6, want, [](double a, double b) { return std::fabs(a - b) < 2e-3; });
            if (!same) std::printf("%s to %s at %g: %s is %g %g %g %g %g %g\n", c.from, c.to, t, value.c_str(), got[0],
                                   got[1], got[2], got[3], got[4], got[5]);
            CHECK(same);
        }
    }
    for (const InterpolationCase& c : kLengths) {
        const double basis = std::string(c.property) == "top" ? 100 : 200;
        for (const double t : {0.25, 0.75}) {
            const std::string value = at(c, t);
            const double got = resolve_length_px(value, -1, ctx, 16, basis);
            const double want = resolve_length_px(t < 0.5 ? c.quarter : c.three_quarters, -2, ctx, 16, basis);
            if (!near(got, want, 0.02)) std::printf("%s %s to %s at %g: %s\n", c.property, c.from, c.to, t, value.c_str());
            CHECK(near(got, want, 0.02));
        }
    }
    for (const InterpolationCase& c : kValues) {
        for (const double t : {0.25, 0.75}) {
            const std::string value = at(c, t), want = t < 0.5 ? c.quarter : c.three_quarters;
            const bool same = parts_of(value) == parts_of(want);
            if (!same) std::printf("%s %s to %s at %g: %s, Chrome %s\n", c.property, c.from, c.to, t, value.c_str(), want.c_str());
            CHECK(same);
        }
    }
}

// Where an animation or an easing leaves off is where the next one starts:
// values this wrote have to be ones it reads, and never grow.
void test_interpolation_reads_what_it_wrote() {
    std::string last;
    for (const auto* list : {kTransforms, kLengths, kValues}) {
        const size_t count = list == kTransforms ? std::size(kTransforms) : list == kLengths ? std::size(kLengths) : std::size(kValues);
        for (size_t i = 0; i < count; ++i) {
            const InterpolationCase& c = list[i];
            std::string value = at(c, 0.4);
            const bool jumps = value == c.from;
            size_t longest = value.size();
            for (int turn = 0; turn < 12; ++turn) {
                const InterpolationCase next = {c.property, value.c_str(), turn % 2 ? c.to : c.from, "", ""};
                std::string then = at(next, 0.3);
                if (jumps) { CHECK(then == value || then == next.to); }
                value = std::move(then);
                longest = std::max(longest, value.size());
            }
            if (longest > 240) std::printf("%s %s to %s: %s\n", c.property, c.from, c.to, value.c_str());
            CHECK(longest <= 240);
        }
    }
    // Overshooting past either end stays a value the property takes.
    CHECK(mix("0px", "10px", -0.5) == "-5px");
    const auto shot = [](const char* property, const char* from, const char* to, double t) {
        return at({property, from, to, "", ""}, t); };
    CHECK(shot("filter", "blur(0)", "blur(4px)", -0.5) == "blur(0px)");
    CHECK(shot("filter", "none", "brightness(3)", -2) == "brightness(0)");
    CHECK(shot("box-shadow", "none", "0 0 4px red", -0.5) == "0px 0px 0px rgba(0, 0, 0, 0)");
    CHECK(shot("visibility", "hidden", "visible", -0.1) == "hidden" && shot("visibility", "hidden", "visible", 1.1) == "visible");
    CHECK(shot("grid-template-rows", "0fr", "1fr", -0.2) == "0fr");
}

// Every shorthand the expander knows has to answer, or transitions that name
// it would not run.
void test_shorthand_longhands() {
    const auto& registry = CssPropertyRegistry::instance();
    const auto names = [&](const char* shorthand) {
        std::string out;
        for (int id : longhands_of(registry.id_of(shorthand))) out += std::string(registry.name_of(id)) + " ";
        return out;
    };
    for (int id = 0; id < registry.count(); ++id) {
        const bool shorthand = is_shorthand(registry.name_of(id));
        CHECK(longhands_of(id).empty() != shorthand);
        if (longhands_of(id).empty() == shorthand) std::printf("     %s\n", std::string(registry.name_of(id)).c_str());
    }
    CHECK_EQ(names("gap"), "row-gap column-gap ");
    CHECK_EQ(names("inset"), "top right bottom left ");
    CHECK_EQ(names("border-color"), "border-top-color border-right-color border-bottom-color border-left-color ");
    CHECK_EQ(names("opacity"), "");
    CHECK(longhands_of(-1).empty());
}

void test_easing_curves() {
    Easing e;

    // Every curve passes through its ends, whatever its shape between them.
    for (const char* name : {"linear", "ease", "ease-in", "ease-out", "ease-in-out",
                             "cubic-bezier(0.68, -0.55, 0.27, 1.55)"}) {
        CHECK(parse_easing(name, &e));
        CHECK(near(e(0.0), 0.0, 1e-3));
        CHECK(near(e(1.0), 1.0, 1e-3));
    }

    CHECK(parse_easing("linear", &e));
    CHECK(near(e(0.25), 0.25, 1e-3));
    CHECK(near(e(0.5), 0.5, 1e-3));

    // `ease` is cubic-bezier(0.25, 0.1, 0.25, 1): ahead of linear in the middle,
    // which is the whole point of it.
    CHECK(parse_easing("ease", &e));
    CHECK(e(0.5) > 0.5);
    CHECK(parse_easing("ease-in", &e));
    CHECK(e(0.5) < 0.5);            // slow to start
    CHECK(parse_easing("ease-out", &e));
    CHECK(e(0.5) > 0.5);            // quick to start

    // A bezier that overshoots is legal and must be allowed to leave 0..1 on
    // the Y axis -- that is what a spring-like curve IS.
    CHECK(parse_easing("cubic-bezier(0.68, -0.55, 0.27, 1.55)", &e));
    bool overshoots = false;
    for (double t = 0; t <= 1.0; t += 0.02) {
        if (e(t) > 1.001 || e(t) < -0.001) overshoots = true;
    }
    CHECK(overshoots);

    // X outside 0..1 is not a function of time and is rejected.
    CHECK(!parse_easing("cubic-bezier(1.5, 0, 0.5, 1)", &e));
    CHECK(!parse_easing("cubic-bezier(0, 0)", &e));
    CHECK(!parse_easing("wobble", &e));

    // Steps. `steps(4, end)` holds 0 through the first quarter and reaches 1
    // only at the end; `start` jumps immediately.
    CHECK(parse_easing("steps(4)", &e));
    CHECK(near(e(0.1), 0.0));
    CHECK(near(e(0.3), 0.25));
    CHECK(near(e(1.0), 1.0));
    CHECK(parse_easing("steps(4, start)", &e));
    CHECK(near(e(0.1), 0.25));
    CHECK(parse_easing("step-start", &e));
    CHECK(near(e(0.01), 1.0));
    CHECK(parse_easing("step-end", &e));
    CHECK(near(e(0.99), 0.0));
    CHECK(!parse_easing("steps(0)", &e));
}

void test_time_parsing() {
    double v = 0;
    CHECK(parse_time_seconds("1.5s", &v) && near(v, 1.5));
    CHECK(parse_time_seconds("300ms", &v) && near(v, 0.3));
    CHECK(parse_time_seconds("0", &v) && near(v, 0));
    CHECK(parse_time_seconds("0s", &v) && near(v, 0));
    // A negative delay is legal: it starts the animation part-way through.
    CHECK(parse_time_seconds("-200ms", &v) && near(v, -0.2));
    CHECK(!parse_time_seconds("300", &v));      // a bare number is not a time
    CHECK(!parse_time_seconds("fast", &v));
    CHECK(!parse_time_seconds("", &v));
}

void test_value_interpolation() {
    // Lengths sharing a unit.
    CHECK(mix("0px", "100px", 0.25) == "25px");
    CHECK(mix("10px", "20px", 0.5) == "15px");
    CHECK(mix("4em", "8em", 0.5) == "6em");
    CHECK(mix("0%", "50%", 0.5) == "25%");

    // Numbers, which is what carries opacity, flex-grow, z-index.
    CHECK(mix("0", "1", 0.5) == "0.5");
    CHECK(mix("1", "0", 0.25) == "0.75");

    // Angles.
    CHECK(mix("0deg", "90deg", 0.5) == "45deg");

    // Colours, premultiplied so a fade to `transparent` does not go through
    // black -- transparent IS rgba(0,0,0,0), and mixing its unpremultiplied
    // channels would darken whatever it fades from.
    CHECK(mix("#000000", "#ffffff", 0.5) == "rgba(128, 128, 128, 1)");
    const std::string faded = mix("#ff0000", "transparent", 0.5);
    CHECK(faded.rfind("rgba(255, 0, 0", 0) == 0);

    // Lists interpolate item by item when they have the same shape, which is
    // how `padding: 4px 8px` and a multi-part shadow get there.
    CHECK(mix("0px 0px", "10px 20px", 0.5) == "5px 10px");
    CHECK(mix("1px, 2px", "3px, 6px", 0.5) == "2px, 4px");

    // Everything else is discrete, and CSS says a discrete property flips at
    // the halfway point.
    CHECK(mix("block", "inline", 0.4) == "block");
    CHECK(mix("block", "inline", 0.6) == "inline");
    // Mixed units need a resolution context this does not have, so they are
    // discrete rather than guessed at.
    CHECK(mix("1em", "20px", 0.4) == "1em");
    CHECK(mix("1em", "20px", 0.6) == "20px");
    // A list whose shape changes is a different value, not a mixable one.
    CHECK(mix("1px 2px", "3px", 0.6) == "3px");

    // The ends are exact, which matters more than anything between them: a
    // transition that does not land on its declared value leaves the document
    // subtly wrong forever.
    CHECK(mix("10px", "250px", 0.0) == "10px");
    CHECK(mix("10px", "250px", 1.0) == "250px");
    CHECK(mix("block", "inline", 1.0) == "inline");
}
