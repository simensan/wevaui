#include "weva/animation.h"

#include "weva/css_number.h"
#include "weva/css_properties.h"
#include "weva/css_value.h"
#include "weva/shorthand.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <string>
#include <vector>

namespace weva {

namespace {

std::string_view trim(std::string_view s) {
    const auto space = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
    };
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    while (!s.empty() && space(s.back())) s.remove_suffix(1);
    return s;
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

// Splits on a separator at paren depth 0.
std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '(') ++depth;
        else if (s[i] == ')') { if (depth > 0) --depth; }
        else if (depth == 0 && (sep == ' ' ? (s[i] == ' ' || s[i] == '\t') : s[i] == sep)) {
            const std::string_view piece = trim(s.substr(start, i - start));
            if (!piece.empty()) out.push_back(piece);
            start = i + 1;
        }
    }
    const std::string_view last = trim(s.substr(start));
    if (!last.empty()) out.push_back(last);
    return out;
}

}   // namespace

double Easing::operator()(double t) const {
    t = std::clamp(t, 0.0, 1.0);
    if (kind == Kind::Steps) {
        const int n = std::max(1, steps);
        double i = std::floor(t * n);
        if (step_position == StepPosition::Start || step_position == StepPosition::JumpBoth) i += 1;
        double denom = n;
        if (step_position == StepPosition::JumpNone) denom = n - 1 > 0 ? n - 1 : 1;
        if (step_position == StepPosition::JumpBoth) denom = n + 1;
        return std::clamp(i / denom, 0.0, 1.0);
    }
    // Newton on x(u) = t, then read y(u). The curve is a function of a
    // parameter, not of x, so x has to be inverted before y means anything.
    const auto bezier = [](double p1, double p2, double u) {
        const double v = 1 - u;
        return 3 * v * v * u * p1 + 3 * v * u * u * p2 + u * u * u;
    };
    const auto slope = [](double p1, double p2, double u) {
        const double v = 1 - u;
        return 3 * v * v * (p1) + 6 * v * u * (p2 - p1) + 3 * u * u * (1 - p2);
    };
    double u = t;
    for (int i = 0; i < 8; ++i) {
        const double x = bezier(x1, x2, u) - t;
        if (std::fabs(x) < 1e-6) break;
        const double d = slope(x1, x2, u);
        if (std::fabs(d) < 1e-9) break;
        u -= x / d;
        u = std::clamp(u, 0.0, 1.0);
    }
    return bezier(y1, y2, u);
}

bool parse_easing(std::string_view raw, Easing* out) {
    raw = trim(raw);
    if (raw.empty() || !out) return false;
    const auto cubic = [&](double a, double b, double c, double d) {
        out->kind = Easing::Kind::CubicBezier;
        out->x1 = a; out->y1 = b; out->x2 = c; out->y2 = d;
        return true;
    };
    if (iequals(raw, "linear")) return cubic(0, 0, 1, 1);
    if (iequals(raw, "ease")) return cubic(0.25, 0.1, 0.25, 1);
    if (iequals(raw, "ease-in")) return cubic(0.42, 0, 1, 1);
    if (iequals(raw, "ease-out")) return cubic(0, 0, 0.58, 1);
    if (iequals(raw, "ease-in-out")) return cubic(0.42, 0, 0.58, 1);
    if (iequals(raw, "step-start")) {
        out->kind = Easing::Kind::Steps;
        out->steps = 1;
        out->step_position = Easing::StepPosition::Start;
        return true;
    }
    if (iequals(raw, "step-end")) {
        out->kind = Easing::Kind::Steps;
        out->steps = 1;
        out->step_position = Easing::StepPosition::End;
        return true;
    }
    const size_t open = raw.find('(');
    if (open == std::string_view::npos || raw.back() != ')') return false;
    const std::string_view name = trim(raw.substr(0, open));
    const std::vector<std::string_view> args =
        split(raw.substr(open + 1, raw.size() - open - 2), ',');
    if (iequals(name, "cubic-bezier")) {
        if (args.size() != 4) return false;
        double v[4];
        for (int i = 0; i < 4; ++i) {
            if (!css_number(args[static_cast<size_t>(i)], &v[i])) return false;
        }
        // x must stay in 0..1 or the curve is not a function of time.
        if (v[0] < 0 || v[0] > 1 || v[2] < 0 || v[2] > 1) return false;
        return cubic(v[0], v[1], v[2], v[3]);
    }
    if (iequals(name, "steps")) {
        if (args.empty() || args.size() > 2) return false;
        int n = 0;
        if (!css_integer(args[0], &n) || n < 1) return false;
        out->kind = Easing::Kind::Steps;
        out->steps = n;
        out->step_position = Easing::StepPosition::End;
        if (args.size() == 2) {
            const std::string_view p = args[1];
            if (iequals(p, "start") || iequals(p, "jump-start")) {
                out->step_position = Easing::StepPosition::Start;
            } else if (iequals(p, "end") || iequals(p, "jump-end")) {
                out->step_position = Easing::StepPosition::End;
            } else if (iequals(p, "jump-none")) {
                out->step_position = Easing::StepPosition::JumpNone;
            } else if (iequals(p, "jump-both")) {
                out->step_position = Easing::StepPosition::JumpBoth;
            } else {
                return false;
            }
        }
        return true;
    }
    return false;
}

bool parse_time_seconds(std::string_view raw, double* out) {
    return out && css_time(raw, out);
}

const std::vector<int>& longhands_of(int property_id) {
    // The expander knows a shorthand's longhands only as what a value of it
    // expands to, so each is asked with a few until one is valid.
    static const std::vector<std::vector<int>> table = [] {
        const auto& registry = CssPropertyRegistry::instance();
        std::vector<std::vector<int>> all(static_cast<size_t>(registry.count()));
        std::vector<ShorthandLonghand> longhands;
        for (int id = 0; id < registry.count(); ++id) {
            for (const char* value : {"none", "auto", "0", "red", "row", "normal", "center", "1px serif"}) {
                longhands.clear();
                if (!expand_shorthand(registry.name_of(id), value, &longhands)) break;
                for (const ShorthandLonghand& longhand : longhands)
                    all[static_cast<size_t>(id)].push_back(registry.id_of(longhand.property));
                if (!longhands.empty()) break;
            }
        }
        return all;
    }();
    static const std::vector<int> none;
    return property_id >= 0 && static_cast<size_t>(property_id) < table.size() ? table[static_cast<size_t>(property_id)] : none;
}

}   // namespace weva
