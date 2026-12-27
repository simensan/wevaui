#include "weva/animation.h"

#include "weva/css_calc.h"
#include "weva/css_number.h"
#include "weva/css_properties.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

// The value part of the way between two others, as CSS text.

namespace weva {
namespace {

std::string_view trim(std::string_view s) {
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; };
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    while (!s.empty() && space(s.back())) s.remove_suffix(1);
    return s;
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

bool iequals(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
        const auto low = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
        return low(x) == low(y);
    });
}

using Tokens = std::vector<std::string_view>;

bool has_list_separator(std::string_view s, char sep) {
    int depth = 0;
    for (char c : s) {
        if (c == '(') ++depth;
        else if (c == ')') { if (depth > 0) --depth; }
        else if (depth == 0 && (sep == ' ' ? (c == ' ' || c == '\t') : c == sep)) return true;
    }
    return false;
}

// Splits on a separator at paren depth 0.
Tokens split(std::string_view s, char sep) {
    Tokens out;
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

std::string num(double v) { return css_number_text(v); }

const char* angle_unit_name(CssAngleUnit u) {
    switch (u) {
        case CssAngleUnit::Deg: return "deg";
        case CssAngleUnit::Rad: return "rad";
        case CssAngleUnit::Grad: return "grad";
        case CssAngleUnit::Turn: return "turn";
    }
    return nullptr;
}

double lerp(double a, double b, double t) { return a + (b - a) * t; }

// From a bare 0 to a length or a percentage, at `share` of the way.
bool interpolate_from_zero(const CssValue& zero, const CssValue& v, double share, std::string* out) {
    if (zero.kind() != CssValueKind::Number || static_cast<const CssNumber&>(zero).value != 0) return false;
    if (v.kind() == CssValueKind::Percentage) {
        *out = num(static_cast<const CssPercentage&>(v).value * share) + "%";
        return true;
    }
    if (v.kind() != CssValueKind::Length) return false;
    const auto& length = static_cast<const CssLength&>(v);
    *out = num(length.value * share) + css_length_unit_suffix(length.unit);
    return true;
}

// One value, when both sides are the same kind and that kind has a meaningful
// midpoint. Returns false for everything else, which the caller turns into a
// discrete flip.
bool interpolate_one(const CssValue& a, const CssValue& b, double t, bool zero_is_length, std::string* out) {
    if (a.kind() != b.kind())
        return zero_is_length && (interpolate_from_zero(a, b, t, out) || interpolate_from_zero(b, a, 1 - t, out));
    switch (a.kind()) {
        case CssValueKind::Number:
            *out = num(lerp(static_cast<const CssNumber&>(a).value,
                            static_cast<const CssNumber&>(b).value, t));
            return true;
        case CssValueKind::Percentage:
            *out = num(lerp(static_cast<const CssPercentage&>(a).value,
                            static_cast<const CssPercentage&>(b).value, t)) + "%";
            return true;
        case CssValueKind::Length: {
            const auto& la = static_cast<const CssLength&>(a);
            const auto& lb = static_cast<const CssLength&>(b);
            // `1em` to `20px` depends on the font size, which this does not
            // have. Where the reader takes a calc(), interpolate_property
            // writes one instead.
            if (la.unit != lb.unit) return false;
            *out = num(lerp(la.value, lb.value, t)) + css_length_unit_suffix(la.unit);
            return true;
        }
        case CssValueKind::Angle: {
            const auto& aa = static_cast<const CssAngle&>(a);
            const auto& ab = static_cast<const CssAngle&>(b);
            if (aa.unit != ab.unit) return false;
            const char* u = angle_unit_name(aa.unit);
            if (!u) return false;
            *out = num(lerp(aa.value, ab.value, t)) + u;
            return true;
        }
        case CssValueKind::Color: {
            const auto& ca = static_cast<const CssColor&>(a);
            const auto& cb = static_cast<const CssColor&>(b);
            // Premultiplied, so a fade to `transparent` does not travel through
            // black on the way: `transparent` is rgba(0,0,0,0), and mixing its
            // UNpremultiplied channels darkens everything it touches.
            const double aa = ca.a, ba = cb.a;
            const double alpha = std::clamp(lerp(aa, ba, t), 0.0, 1.0);
            const auto channel = [&](double x, double y) {
                if (alpha <= 0) return 0;
                return static_cast<int>(std::lround(std::clamp(lerp(x * aa, y * ba, t) / alpha, 0.0, 255.0)));
            };
            char buf[64];
            std::snprintf(buf, sizeof(buf), "rgba(%d, %d, %d, %s)", channel(ca.r, cb.r), channel(ca.g, cb.g),
                          channel(ca.b, cb.b), num(alpha).c_str());
            *out = buf;
            return true;
        }
        default:
            return false;
    }
}

// A length as what it has of each unit: calc(50% - 2 * 1em) is 50 of % and -2
// of em. Lengths in any units can then be mixed without knowing what one is.
using Length = std::vector<std::pair<CssLengthUnit, double>>;

void add(Length* to, const Length& more, double factor) {
    for (const auto& term : more) {
        const auto same = std::find_if(to->begin(), to->end(), [&](const auto& has) { return has.first == term.first; });
        if (same != to->end()) same->second += term.second * factor;
        else to->emplace_back(term.first, term.second * factor);
    }
}

// `scalar` is set instead when the expression is a plain number.
bool read_terms(const CalcNode& node, Length* out, double* scalar, bool* is_number) {
    *is_number = false;
    switch (node.tag()) {
        case CalcNode::Tag::Length: {
            const auto& length = static_cast<const CalcLengthNode&>(node);
            out->assign(1, {length.unit, length.value});
            return true;
        }
        case CalcNode::Tag::Percentage:
            out->assign(1, {CssLengthUnit::Percent, static_cast<const CalcPercentageNode&>(node).value});
            return true;
        case CalcNode::Tag::Number:
            *scalar = static_cast<const CalcNumberNode&>(node).value;
            return *is_number = true;
        case CalcNode::Tag::Binary: {
            const auto& sum = static_cast<const CalcBinaryNode&>(node);
            Length a, b;
            double x = 0, y = 0;
            bool a_number = false, b_number = false;
            if (!read_terms(*sum.left, &a, &x, &a_number) || !read_terms(*sum.right, &b, &y, &b_number)) return false;
            const bool scales = sum.op == CalcOp::Mul || sum.op == CalcOp::Div;
            if (a_number && b_number) {
                if (sum.op == CalcOp::Div && y == 0) return false;
                *scalar = sum.op == CalcOp::Add ? x + y : sum.op == CalcOp::Sub ? x - y : sum.op == CalcOp::Mul ? x * y : x / y;
                return *is_number = true;
            }
            if (!scales) {
                if (a_number || b_number) return false;
                *out = std::move(a);
                add(out, b, sum.op == CalcOp::Sub ? -1 : 1);
                return true;
            }
            if (!a_number && !b_number) return false;
            if (sum.op == CalcOp::Div && (a_number || y == 0)) return false;
            out->clear();
            add(out, a_number ? b : a, a_number ? x : sum.op == CalcOp::Div ? 1 / y : y);
            return true;
        }
        default:
            return false;   // min(), max() and clamp() are not sums
    }
}

bool read_length(std::string_view text, Length* out) {
    CssParseError error;
    const CssValuePtr v = parse_css_value(text, &error);
    out->clear();
    if (!v) return false;
    switch (v->kind()) {
        case CssValueKind::Number:
            return static_cast<const CssNumber&>(*v).value == 0;
        case CssValueKind::Percentage:
            out->assign(1, {CssLengthUnit::Percent, static_cast<const CssPercentage&>(*v).value});
            return true;
        case CssValueKind::Length:
            out->assign(1, {static_cast<const CssLength&>(*v).unit, static_cast<const CssLength&>(*v).value});
            return true;
        case CssValueKind::Calc: {
            const auto& calc = static_cast<const CssCalc&>(*v);
            double scalar = 0;
            bool is_number = false;
            return calc.expression && read_terms(*calc.expression, out, &scalar, &is_number) && !is_number;
        }
        default:
            return false;
    }
}

Length mix(const Length& a, const Length& b, double t) {
    Length out;
    add(&out, a, 1 - t);
    add(&out, b, t);
    return out;
}

std::string text_of(const Length& length) {
    std::string out;
    int terms = 0;
    for (const auto& term : length) {
        const std::string number = num(term.second);
        if (number == "0") continue;
        out += (terms++ ? " + " : "") + number + css_length_unit_suffix(term.first);
    }
    // A percentage of 0 is still one: some properties read it as `auto`.
    if (!terms) return !length.empty() && length[0].first == CssLengthUnit::Percent ? "0%" : "0px";
    return terms == 1 ? out : "calc(" + out + ")";
}

struct Function {
    std::string name;
    std::string_view arguments;
};

// `name(...) name(...)`, or nothing for `none`.
bool read_functions(std::string_view text, std::vector<Function>* out) {
    out->clear();
    if (iequals(text, "none")) return true;
    for (const std::string_view piece : split(text, ' ')) {
        // translate(1px)rotate(1deg) needs no space.
        size_t at = 0;
        while (at < piece.size()) {
            const size_t open = piece.find('(', at);
            if (open == std::string_view::npos || open == at) return false;
            size_t close = open;
            for (int depth = 0; close < piece.size(); ++close) {
                if (piece[close] == '(') ++depth;
                else if (piece[close] == ')' && --depth == 0) break;
            }
            if (close == piece.size()) return false;
            out->push_back({lower(piece.substr(at, open - at)), trim(piece.substr(open + 1, close - open - 1))});
            at = close + 1;
        }
    }
    return !out->empty();
}

// ---- transform (CSS Transforms 1 §12) ------------------------------------

struct Step {
    enum class Kind { Translate, Scale, Rotate, RotateX, RotateY, Rotate3d, Skew, SkewX, SkewY, Matrix, Perspective } kind;
    Length x, y;                   // Translate
    std::array<double, 6> v{};     // the numbers, or degrees, of every other
    std::string axis;              // Rotate3d
};

// What a function does to the plane: like painting, this drops the third axis.
bool read_step(const Function& f, Step* out) {
    using Kind = Step::Kind;
    const Tokens args = split(f.arguments, ',');
    const size_t n = args.size();
    if (n == 0) return false;
    auto& v = out->v;
    const std::string& name = f.name;
    const auto numbers = [&](std::initializer_list<size_t> from) {
        size_t at = 0;
        for (const size_t i : from)
            if (i >= n || !css_number_or_percentage(args[i], &v[at++])) return false;
        return true;
    };
    if (name == "translate" || name == "translate3d") {
        out->kind = Kind::Translate;
        return read_length(args[0], &out->x) && (n < 2 || read_length(args[1], &out->y));
    }
    if (name == "translatex") { out->kind = Kind::Translate; return read_length(args[0], &out->x); }
    if (name == "translatey") { out->kind = Kind::Translate; return read_length(args[0], &out->y); }
    if (name == "translatez") { out->kind = Kind::Translate; return true; }
    if (name == "scale") { out->kind = Kind::Scale; return n < 2 ? numbers({0, 0}) : numbers({0, 1}); }
    if (name == "scale3d") { out->kind = Kind::Scale; return numbers({0, 1}); }
    if (name == "scalex") { out->kind = Kind::Scale; v[1] = 1; return numbers({0}); }
    if (name == "scaley") { out->kind = Kind::Scale; v[0] = 1; return css_number_or_percentage(args[0], &v[1]); }
    if (name == "scalez") { out->kind = Kind::Scale; v[0] = v[1] = 1; return true; }
    if (name == "matrix") { out->kind = Kind::Matrix; return numbers({0, 1, 2, 3, 4, 5}); }
    if (name == "matrix3d") { out->kind = Kind::Matrix; return n == 16 && numbers({0, 1, 4, 5, 12, 13}); }
    if (name == "perspective") { out->kind = Kind::Perspective; return true; }
    if (name == "skew") {
        out->kind = Kind::Skew;
        return css_angle(args[0], &v[0]) && (n < 2 || css_angle(args[1], &v[1]));
    }
    if (name == "rotate3d") {
        if (n != 4) return false;
        out->kind = Kind::Rotate3d;
        double part = 0;
        for (size_t i = 0; i < 3; ++i) {
            if (!css_number(args[i], &part)) return false;
            out->axis += num(part) + ", ";
        }
        return css_angle(args[3], &v[0]);
    }
    out->kind = name == "rotate" || name == "rotatez" ? Kind::Rotate : name == "rotatex" ? Kind::RotateX
              : name == "rotatey" ? Kind::RotateY : name == "skewx" ? Kind::SkewX : Kind::SkewY;
    if (out->kind == Kind::SkewY && name != "skewy") return false;
    return css_angle(args[0], &v[0]);
}

// The step of the same kind that does nothing.
Step identity_of(const Step& step) {
    Step out;
    out.kind = step.kind;
    out.axis = step.axis;
    if (step.kind == Step::Kind::Scale) out.v = {1, 1};
    if (step.kind == Step::Kind::Matrix) out.v = {1, 0, 0, 1};
    return out;
}

struct Decomposed { double scale_x = 1, scale_y = 1, skew = 0, angle = 0; };

// CSS Transforms 1 §12.1: rotate * skew * scale. False when it cannot be.
bool decompose(double a, double b, double c, double d, Decomposed* out) {
    const double determinant = a * d - b * c;
    if (determinant == 0 || !std::isfinite(determinant)) return false;
    if (determinant < 0) {   // one axis is flipped
        if (a < d) { out->scale_x = -1; a = -a; b = -b; }
        else { out->scale_y = -1; c = -c; d = -d; }
    }
    const double along_x = std::hypot(a, b);
    a /= along_x;
    b /= along_x;
    const double lean = a * c + b * d;
    const double along_y = std::hypot(c - lean * a, d - lean * b);
    out->scale_x *= along_x;
    out->scale_y *= along_y;
    out->skew = lean / along_y;
    out->angle = std::atan2(b, a);
    return true;
}

bool mix_matrices(const std::array<double, 4>& from, const std::array<double, 4>& to, double t, std::array<double, 4>* out) {
    Decomposed a, b;
    if (!decompose(from[0], from[1], from[2], from[3], &a) || !decompose(to[0], to[1], to[2], to[3], &b)) return false;
    constexpr double kTurn = 2 * 3.14159265358979323846;
    double turn = b.angle - a.angle;
    if (turn > kTurn / 2) turn -= kTurn;
    if (turn < -kTurn / 2) turn += kTurn;
    const double angle = a.angle + turn * t, cos = std::cos(angle), sin = std::sin(angle);
    const double sx = lerp(a.scale_x, b.scale_x, t), sy = lerp(a.scale_y, b.scale_y, t), skew = lerp(a.skew, b.skew, t);
    *out = {sx * cos, sx * sin, sy * (skew * cos - sin), sy * (skew * sin + cos)};
    return true;
}

std::string matrix_text(const std::array<double, 4>& m, double x, double y) {
    std::string out = "matrix(";
    for (const double v : m) out += css_number_text(v, 6) + ", ";
    return out + css_number_text(x, 6) + ", " + css_number_text(y, 6) + ")";
}

// Steps from `at` on, as one matrix and a translation whose x may have a share
// of the box's width and whose y one of its height.
bool combine(const std::vector<Step>& steps, size_t at, std::array<double, 4>* m, Length* x, Length* y) {
    *m = {1, 0, 0, 1};
    const auto of_box = [](const Length& length) {
        return std::any_of(length.begin(), length.end(), [](const auto& term) {
            return term.first == CssLengthUnit::Percent && term.second != 0; });
    };
    const auto radians = [](double degrees) { return degrees * 3.14159265358979323846 / 180; };
    for (; at < steps.size(); ++at) {
        const Step& step = steps[at];
        std::array<double, 4> next = {1, 0, 0, 1};
        Length dx = step.x, dy = step.y;
        switch (step.kind) {
            case Step::Kind::Translate: case Step::Kind::Perspective: break;
            case Step::Kind::Scale: next = {step.v[0], 0, 0, step.v[1]}; break;
            case Step::Kind::Rotate: {
                const double r = radians(step.v[0]);
                next = {std::cos(r), std::sin(r), -std::sin(r), std::cos(r)};
                break;
            }
            case Step::Kind::Skew: next = {1, std::tan(radians(step.v[1])), std::tan(radians(step.v[0])), 1}; break;
            case Step::Kind::SkewX: next = {1, 0, std::tan(radians(step.v[0])), 1}; break;
            case Step::Kind::SkewY: next = {1, std::tan(radians(step.v[0])), 0, 1}; break;
            case Step::Kind::Matrix:
                next = {step.v[0], step.v[1], step.v[2], step.v[3]};
                dx.assign(1, {CssLengthUnit::Px, step.v[4]});
                dy.assign(1, {CssLengthUnit::Px, step.v[5]});
                break;
            default: return false;   // out of the plane
        }
        const auto [a, b, c, d] = *m;
        if ((c != 0 && of_box(dy)) || (b != 0 && of_box(dx))) return false;
        add(x, dx, a);
        add(x, dy, c);
        add(y, dx, b);
        add(y, dy, d);
        *m = {a * next[0] + c * next[1], b * next[0] + d * next[1], a * next[2] + c * next[3], b * next[2] + d * next[3]};
    }
    return true;
}

bool mix_steps(const Step& a, const Step& b, double t, std::string* out) {
    using Kind = Step::Kind;
    const auto angle = [&](const char* name) { return name + num(lerp(a.v[0], b.v[0], t)) + "deg)"; };
    switch (a.kind) {
        case Kind::Translate: *out = "translate(" + text_of(mix(a.x, b.x, t)) + ", " + text_of(mix(a.y, b.y, t)) + ")"; return true;
        case Kind::Scale:
            *out = "scale(" + css_number_text(lerp(a.v[0], b.v[0], t), 6) + ", " + css_number_text(lerp(a.v[1], b.v[1], t), 6) + ")";
            return true;
        case Kind::Rotate: *out = angle("rotate("); return true;
        case Kind::RotateX: *out = angle("rotateX("); return true;
        case Kind::RotateY: *out = angle("rotateY("); return true;
        case Kind::SkewX: *out = angle("skewX("); return true;
        case Kind::SkewY: *out = angle("skewY("); return true;
        case Kind::Skew: *out = "skew(" + num(lerp(a.v[0], b.v[0], t)) + "deg, " + num(lerp(a.v[1], b.v[1], t)) + "deg)"; return true;
        case Kind::Rotate3d: *out = "rotate3d(" + a.axis + num(lerp(a.v[0], b.v[0], t)) + "deg)"; return true;
        case Kind::Perspective: out->clear(); return true;
        case Kind::Matrix: {
            std::array<double, 4> m;
            if (!mix_matrices({a.v[0], a.v[1], a.v[2], a.v[3]}, {b.v[0], b.v[1], b.v[2], b.v[3]}, t, &m)) return false;
            *out = matrix_text(m, lerp(a.v[4], b.v[4], t), lerp(a.v[5], b.v[5], t));
            return true;
        }
    }
    return false;
}

bool mix_transforms(std::string_view from, std::string_view to, double t, std::string* out) {
    std::vector<Function> functions;
    std::vector<Step> a, b;
    for (const auto& side : {std::make_pair(from, &a), std::make_pair(to, &b)}) {
        if (!read_functions(side.first, &functions)) return false;
        for (const Function& f : functions) {
            side.second->emplace_back();
            if (!read_step(f, &side.second->back())) return false;
        }
    }
    std::string text, piece;
    const auto append = [&](const std::string& more) {
        if (!text.empty() && !more.empty()) text += ' ';
        text += more;
    };
    size_t i = 0;
    // The shorter list goes on with steps that do nothing.
    for (; i < std::max(a.size(), b.size()); ++i) {
        const Step& x = i < a.size() ? a[i] : b[i];
        const Step& y = i < b.size() ? b[i] : a[i];
        if (x.kind != y.kind || x.axis != y.axis) break;
        if (!mix_steps(i < a.size() ? x : identity_of(y), i < b.size() ? y : identity_of(x), t, &piece)) return false;
        append(piece);
    }
    if (i < std::max(a.size(), b.size())) {
        std::array<double, 4> ma, mb, m;
        Length ax, ay, bx, by;
        if (!combine(a, i, &ma, &ax, &ay) || !combine(b, i, &mb, &bx, &by) || !mix_matrices(ma, mb, t, &m)) return false;
        append("translate(" + text_of(mix(ax, bx, t)) + ", " + text_of(mix(ay, by, t)) + ")");
        append(matrix_text(m, 0, 0));
    }
    *out = text.empty() ? "translate(0px, 0px)" : text;
    return true;
}

// ---- shadows and filters -------------------------------------------------

struct ShadowText {
    bool inset = false;
    std::array<Length, 4> lengths;   // x, y, blur, spread
    size_t written = 0;
    std::string color = "currentcolor";
};

bool read_shadow(std::string_view text, ShadowText* out) {
    bool colored = false;
    for (const std::string_view token : split(text, ' ')) {
        Length length;
        if (iequals(token, "inset")) out->inset = true;
        else if (read_length(token, &length)) {
            if (out->written == 4) return false;
            out->lengths[out->written++] = std::move(length);
        } else {
            if (colored) return false;
            colored = true;
            out->color = token;
        }
    }
    return out->written >= 2;
}

bool mix_colors(std::string a, std::string b, std::string_view current, double t, std::string* out) {
    if (iequals(a, b)) { *out = a; return true; }
    for (std::string* side : {&a, &b}) {
        if (!iequals(*side, "currentcolor")) continue;
        if (current.empty()) return false;
        *side = current;
    }
    CssParseError error;
    const CssValuePtr va = parse_css_value(a, &error), vb = parse_css_value(b, &error);
    return va && vb && va->kind() == CssValueKind::Color && vb->kind() == CssValueKind::Color &&
           interpolate_one(*va, *vb, t, false, out);
}

bool mix_shadows(const ShadowText& a, const ShadowText& b, std::string_view current, double t, std::string* out) {
    if (a.inset != b.inset) return false;
    std::string color;
    if (!mix_colors(a.color, b.color, current, t, &color)) return false;
    *out = a.inset ? "inset " : "";
    for (size_t i = 0; i < std::max(a.written, b.written); ++i) {
        Length length = mix(a.lengths[i], b.lengths[i], t);
        // An easing that overshoots must not make the blur negative.
        if (i == 2 && length.size() == 1) length[0].second = std::max(0.0, length[0].second);
        *out += text_of(length) + ' ';
    }
    *out += color;
    return true;
}

ShadowText invisible(const ShadowText& like) {
    ShadowText out;
    out.inset = like.inset;
    out.color = "transparent";
    return out;
}

bool mix_shadow_lists(std::string_view from, std::string_view to, std::string_view current, double t, std::string* out) {
    const auto read = [](std::string_view text, std::vector<ShadowText>* list) {
        if (iequals(text, "none")) return true;
        for (const std::string_view item : split(text, ',')) {
            list->emplace_back();
            if (!read_shadow(item, &list->back())) return false;
        }
        return true;
    };
    std::vector<ShadowText> a, b;
    if (!read(from, &a) || !read(to, &b)) return false;
    std::string text, piece;
    for (size_t i = 0; i < std::max(a.size(), b.size()); ++i) {
        const ShadowText x = i < a.size() ? a[i] : invisible(b[i]), y = i < b.size() ? b[i] : invisible(a[i]);
        if (!mix_shadows(x, y, current, t, &piece)) return false;
        text += (i ? ", " : "") + piece;
    }
    *out = std::move(text);
    return true;
}

bool mix_filters(std::string_view from, std::string_view to, std::string_view current, double t, std::string* out) {
    std::vector<Function> a, b;
    if (!read_functions(from, &a) || !read_functions(to, &b)) return false;
    std::string text;
    for (size_t i = 0; i < std::max(a.size(), b.size()); ++i) {
        const Function* x = i < a.size() ? &a[i] : nullptr;
        const Function* y = i < b.size() ? &b[i] : nullptr;
        const std::string& name = (x ? x : y)->name;
        if (x && y && x->name != y->name) return false;
        std::string piece;
        if (name == "drop-shadow") {
            ShadowText sa, sb;
            if ((x && !read_shadow(x->arguments, &sa)) || (y && !read_shadow(y->arguments, &sb))) return false;
            if (!mix_shadows(x ? sa : invisible(sb), y ? sb : invisible(sa), current, t, &piece)) return false;
        } else if (name == "blur") {
            Length la, lb;
            if ((x && !x->arguments.empty() && !read_length(x->arguments, &la)) ||
                (y && !y->arguments.empty() && !read_length(y->arguments, &lb))) return false;
            Length length = mix(la, lb, t);
            if (length.size() == 1) length[0].second = std::max(0.0, length[0].second);
            piece = text_of(length);
        } else if (name == "hue-rotate") {
            double da = 0, db = 0;
            if ((x && !x->arguments.empty() && !css_angle(x->arguments, &da)) ||
                (y && !y->arguments.empty() && !css_angle(y->arguments, &db))) return false;
            piece = num(lerp(da, db, t)) + "deg";
        } else {
            const bool grows = name == "grayscale" || name == "sepia" || name == "invert";
            if (!grows && name != "brightness" && name != "contrast" && name != "saturate" && name != "opacity") return false;
            const auto amount = [&](const Function* f, double* v) {
                *v = f || !grows ? 1 : 0;
                return !f || f->arguments.empty() || css_number_or_percentage(f->arguments, v);
            };
            double va = 0, vb = 0;
            if (!amount(x, &va) || !amount(y, &vb)) return false;
            piece = num(std::max(0.0, lerp(va, vb, t)));
        }
        text += (i ? " " : "") + name + "(" + piece + ")";
    }
    *out = std::move(text);
    return true;
}

// ---- clip-path and the individual transforms -----------------------------

// Tokens in pairs, each the same on both sides or a length on both.
bool mix_tokens(const Tokens& a, const Tokens& b, double t, std::string* out) {
    if (a.size() != b.size()) return false;
    out->clear();
    for (size_t i = 0; i < a.size(); ++i) {
        if (i) *out += ' ';
        Length x, y;
        if (iequals(a[i], b[i])) *out += a[i];
        else if (read_length(a[i], &x) && read_length(b[i], &y)) *out += text_of(mix(x, y, t));
        else return false;
    }
    return true;
}

bool mix_shapes(std::string_view from, std::string_view to, double t, std::string* out) {
    std::vector<Function> a, b;
    if (!read_functions(from, &a) || !read_functions(to, &b) || a.size() != 1 || b.size() != 1 || a[0].name != b[0].name)
        return false;
    const std::string& name = a[0].name;
    std::string text, piece;
    if (name == "polygon") {
        const Tokens x = split(a[0].arguments, ','), y = split(b[0].arguments, ',');
        if (x.size() != y.size()) return false;
        for (size_t i = 0; i < x.size(); ++i) {
            if (!mix_tokens(split(x[i], ' '), split(y[i], ' '), t, &piece)) return false;
            text += (i ? ", " : "") + piece;
        }
    } else if (name == "circle" || name == "ellipse" || name == "inset") {
        // The part after `at` or `round`, when only one side has it, is the
        // centre or square corners on the other.
        const bool inset = name == "inset";
        const std::string_view word = inset ? "round" : "at";
        const auto parts = [&](std::string_view arguments, Tokens* first, Tokens* second) {
            Tokens* to_list = first;
            for (const std::string_view token : split(arguments, ' ')) {
                if (iequals(token, word)) to_list = second;
                else to_list->push_back(token);
            }
            if (inset && !first->empty()) {
                if (first->size() < 2) first->push_back((*first)[0]);
                if (first->size() < 3) first->push_back((*first)[0]);
                if (first->size() < 4) first->push_back((*first)[1]);
            }
        };
        Tokens a1, a2, b1, b2;
        parts(a[0].arguments, &a1, &a2);
        parts(b[0].arguments, &b1, &b2);
        // Only as many of the four sides as say something new.
        for (size_t last = inset && a1.size() == 4 && b1.size() == 4 ? 3 : 0; last > 0; --last) {
            const size_t same = last == 3 ? 1 : 0;
            if (a1[last] != a1[same] || b1[last] != b1[same]) break;
            a1.pop_back();
            b1.pop_back();
        }
        if (!mix_tokens(a1, b1, t, &text)) return false;
        if (a2.empty()) a2.assign(b2.size(), inset ? "0px" : "50%");
        if (b2.empty()) b2.assign(a2.size(), inset ? "0px" : "50%");
        if (!mix_tokens(a2, b2, t, &piece)) return false;
        if (!piece.empty()) text += (text.empty() ? "" : " ") + std::string(word) + " " + piece;
    } else {
        return false;
    }
    *out = name + "(" + text + ")";
    return true;
}

// The `translate`, `scale` and `rotate` properties.
bool mix_translate(std::string_view from, std::string_view to, double t, std::string* out) {
    Tokens a = split(iequals(from, "none") ? "0px" : from, ' '), b = split(iequals(to, "none") ? "0px" : to, ' ');
    a.resize(std::max(a.size(), b.size()), "0px");
    b.resize(a.size(), "0px");
    return mix_tokens(a, b, t, out);
}

bool mix_scale(std::string_view from, std::string_view to, double t, std::string* out) {
    double v[2][3] = {{1, 1, 1}, {1, 1, 1}};
    size_t most = 1;
    for (int side = 0; side < 2; ++side) {
        const std::string_view text = side ? to : from;
        if (iequals(text, "none")) continue;
        const Tokens tokens = split(text, ' ');
        if (tokens.empty() || tokens.size() > 3) return false;
        for (size_t i = 0; i < tokens.size(); ++i)
            if (!css_number_or_percentage(tokens[i], &v[side][i])) return false;
        if (tokens.size() == 1) v[side][1] = v[side][0];
        most = std::max(most, tokens.size());
    }
    out->clear();
    for (size_t i = 0; i < most; ++i) *out += (i ? " " : "") + css_number_text(lerp(v[0][i], v[1][i], t), 6);
    return true;
}

bool mix_rotate(std::string_view from, std::string_view to, double t, std::string* out) {
    std::string axis[2];
    double degrees[2] = {0, 0};
    for (int side = 0; side < 2; ++side) {
        const std::string_view text = side ? to : from;
        if (iequals(text, "none")) continue;
        const Tokens tokens = split(text, ' ');
        const size_t angle = !tokens.empty() && css_angle(tokens.back(), &degrees[side]) ? tokens.size() - 1 : 0;
        if (tokens.empty() || !css_angle(tokens[angle], &degrees[side])) return false;
        for (size_t i = 0; i < tokens.size(); ++i)
            if (i != angle) axis[side] += lower(tokens[i]) + " ";
        if (axis[side] == "z ") axis[side].clear();
    }
    if (iequals(from, "none")) axis[0] = axis[1];
    if (iequals(to, "none")) axis[1] = axis[0];
    if (axis[0] != axis[1]) return false;
    *out = axis[0] + num(lerp(degrees[0], degrees[1], t)) + "deg";
    return true;
}

// Grid tracks, whose `fr` are not lengths.
bool mix_tracks(std::string_view from, std::string_view to, double t, std::string* out) {
    const Tokens a = split(from, ' '), b = split(to, ' ');
    if (a.empty() || a.size() != b.size()) return false;
    const auto fraction = [](std::string_view token, double* v) {
        return token.size() > 2 && iequals(token.substr(token.size() - 2), "fr") && css_number(token.substr(0, token.size() - 2), v);
    };
    std::string text, piece;
    for (size_t i = 0; i < a.size(); ++i) {
        double x = 0, y = 0;
        if (fraction(a[i], &x) && fraction(b[i], &y)) piece = num(std::max(0.0, lerp(x, y, t))) + "fr";
        else if (!mix_tokens({a[i]}, {b[i]}, t, &piece)) return false;
        text += (i ? " " : "") + piece;
    }
    *out = std::move(text);
    return true;
}

enum class How : uint8_t { Value, LineHeight, Length, Integer, Shown, Transform, Shadow, Filter, Shape, Translate, Scale, Rotate, Tracks };

How how_to_mix(int property_id) {
    static const std::vector<How> table = [] {
        const auto& registry = CssPropertyRegistry::instance();
        std::vector<How> out(static_cast<size_t>(registry.count()), How::Value);
        const auto set = [&](How how, std::initializer_list<const char*> names) {
            for (const char* name : names) {
                const int id = registry.id_of(name);
                if (id != kCustomPropertyId) out[static_cast<size_t>(id)] = how;
            }
        };
        // In these a number means something else than a length of that many px.
        set(How::LineHeight, {"line-height", "tab-size", "border-image-width", "border-image-outset"});
        set(How::Length, {"width", "height", "min-width", "min-height", "max-width", "max-height", "top", "right", "bottom",
                          "left", "margin-top", "margin-right", "margin-bottom", "margin-left", "padding-top", "padding-right",
                          "padding-bottom", "padding-left", "flex-basis", "row-gap", "column-gap"});
        set(How::Integer, {"z-index", "order"});
        set(How::Shown, {"visibility", "display"});
        set(How::Transform, {"transform"});
        set(How::Shadow, {"box-shadow", "text-shadow"});
        set(How::Filter, {"filter", "backdrop-filter"});
        set(How::Shape, {"clip-path"});
        set(How::Translate, {"translate"});
        set(How::Scale, {"scale"});
        set(How::Rotate, {"rotate"});
        set(How::Tracks, {"grid-template-columns", "grid-template-rows"});
        return out;
    }();
    return property_id >= 0 && static_cast<size_t>(property_id) < table.size() ? table[static_cast<size_t>(property_id)] : How::Value;
}

}   // namespace

bool interpolate_property(int property_id, std::string_view from, std::string_view to, double t, std::string* out,
                          std::string_view current_color) {
    if (!out) return false;
    from = trim(from);
    to = trim(to);
    if (from == to) { *out = std::string(to); return true; }
    bool mixed = false;
    switch (how_to_mix(property_id)) {
        case How::Value: return interpolate_css(from, to, t, out);
        case How::LineHeight: return interpolate_css(from, to, t, out, false);
        case How::Length: {
            Length a, b;
            mixed = read_length(from, &a) && read_length(to, &b);
            if (mixed) *out = text_of(mix(a, b, t));
            break;
        }
        case How::Integer: {
            int a = 0, b = 0;
            mixed = css_integer(from, &a) && css_integer(to, &b);
            if (mixed) *out = css_number_text(std::floor(lerp(a, b, t) + 0.5), 0);
            break;
        }
        case How::Shown: {
            // What is shown at one end is shown all the way, or a menu that
            // fades out would be gone halfway.
            const auto shown = [](std::string_view v) {
                return !iequals(v, "hidden") && !iequals(v, "collapse") && !iequals(v, "none"); };
            mixed = shown(from) != shown(to);
            if (mixed) *out = std::string(t <= 0 ? from : t >= 1 ? to : shown(from) ? from : to);
            break;
        }
        case How::Transform: mixed = mix_transforms(from, to, t, out); break;
        case How::Shadow: mixed = mix_shadow_lists(from, to, current_color, t, out); break;
        case How::Filter: mixed = mix_filters(from, to, current_color, t, out); break;
        case How::Shape: mixed = mix_shapes(from, to, t, out); break;
        case How::Translate: mixed = mix_translate(from, to, t, out); break;
        case How::Scale: mixed = mix_scale(from, to, t, out); break;
        case How::Rotate: mixed = mix_rotate(from, to, t, out); break;
        case How::Tracks: mixed = mix_tracks(from, to, t, out); break;
    }
    if (!mixed) *out = std::string(t < 0.5 ? from : to);
    return true;
}

bool interpolate_css(std::string_view from, std::string_view to, double t, std::string* out, bool zero_is_length) {
    if (!out) return false;
    from = trim(from);
    to = trim(to);
    if (from == to) { *out = std::string(to); return true; }

    // The discrete rule, which is also the fallback for everything that cannot
    // be mixed: CSS Transitions L1 §4 flips at the halfway point.
    const auto discrete = [&] {
        *out = std::string(t < 0.5 ? from : to);
        return true;
    };
    if (from.empty() || to.empty()) return discrete();

    // Lists interpolate item by item when they have the same shape, which is
    // what carries `4px 8px`. A different length means a different shape, and
    // that is discrete.
    for (const char sep : {',', ' '}) {
        // Scalar endpoints (including functions with internal separators)
        // cannot form matching multi-item lists. Avoid four temporary vectors.
        if (!has_list_separator(from, sep) || !has_list_separator(to, sep)) continue;
        const Tokens a = split(from, sep);
        const Tokens b = split(to, sep);
        if (a.size() < 2 || a.size() != b.size()) continue;
        std::string joined;
        for (size_t i = 0; i < a.size(); ++i) {
            std::string piece;
            if (!interpolate_css(a[i], b[i], t, &piece, zero_is_length)) return discrete();
            if (i) joined += (sep == ',' ? ", " : " ");
            joined += piece;
        }
        *out = joined;
        return true;
    }

    CssParseError err;
    const CssValuePtr va = parse_css_value(from, &err);
    const CssValuePtr vb = parse_css_value(to, &err);
    if (!va || !vb) return discrete();
    if (interpolate_one(*va, *vb, t, zero_is_length, out)) return true;
    return discrete();
}

}   // namespace weva
