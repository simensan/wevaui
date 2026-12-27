#include "weva/css_number.h"

#include "weva/charconv_compat.h"
#include "weva/css_calc.h"
#include "weva/css_token.h"

#include <cmath>
#include <cstdio>
#include <limits>

namespace weva {
namespace {

std::string_view trim(std::string_view s) {
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; };
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    while (!s.empty() && space(s.back())) s.remove_suffix(1);
    return s;
}

// The number a token starts with, and what follows it.
bool leading_number(std::string_view s, double* out, std::string_view* rest) {
    if (!s.empty() && s.front() == '+') {
        s.remove_prefix(1);
        if (!s.empty() && s.front() == '-') return false;
    }
    double v = 0;
    const auto end = from_chars_double(s.data(), s.data() + s.size(), v);
    if (end.ec != std::errc() || !std::isfinite(v)) return false;
    *out = v;
    *rest = s.substr(static_cast<size_t>(end.ptr - s.data()));
    return true;
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool is_unit(std::string_view text, std::string_view unit) {
    if (text.size() != unit.size()) return false;
    for (size_t i = 0; i < text.size(); ++i)
        if (lower(text[i]) != unit[i]) return false;
    return true;
}

// A math function of one type. Percentages are of 1.
bool math_function(std::string_view s, CalcType type, double* out) {
    if (s.empty() || s.back() != ')') return false;
    CssParseError error;
    const CssValuePtr v = parse_css_value(s, &error);
    if (!v || v->kind() != CssValueKind::Calc) return false;
    const auto& calc = static_cast<const CssCalc&>(*v);
    if (!calc.expression || calc_classify(*calc.expression) != type) return false;
    LengthContext ctx;
    ctx.has_basis = type == CalcType::Percentage;
    ctx.basis_pixels = 1;
    double value = 0;
    if (!calc.evaluate(ctx, &value, nullptr) || !std::isfinite(value)) return false;
    *out = value;
    return true;
}

} // namespace

bool css_number(std::string_view text, double* out) {
    text = trim(text);
    std::string_view rest;
    double v = 0;
    if (!leading_number(text, &v, &rest)) return math_function(text, CalcType::Number, out);
    if (!rest.empty()) return false;
    *out = v;
    return true;
}

bool css_number_or_percentage(std::string_view text, double* out) {
    text = trim(text);
    std::string_view rest;
    double v = 0;
    if (!leading_number(text, &v, &rest))
        return math_function(text, CalcType::Number, out) || math_function(text, CalcType::Percentage, out);
    if (!rest.empty() && rest != "%") return false;
    *out = rest.empty() ? v : v / 100;
    return true;
}

bool css_integer(std::string_view text, int* out) {
    text = trim(text);
    double v = 0;
    std::string_view rest;
    if (leading_number(text, &v, &rest)) {
        if (!rest.empty() || text.find_first_of(".eE") != std::string_view::npos) return false;
    } else if (!math_function(text, CalcType::Number, &v)) {
        return false;
    }
    v = std::floor(v + 0.5);
    constexpr int kMin = std::numeric_limits<int>::min(), kMax = std::numeric_limits<int>::max();
    *out = v <= kMin ? kMin : v >= kMax ? kMax : static_cast<int>(v);
    return true;
}

bool css_angle(std::string_view text, double* degrees) {
    text = trim(text);
    std::string_view unit;
    double v = 0;
    if (!leading_number(text, &v, &unit)) return math_function(text, CalcType::Angle, degrees);
    if (is_unit(unit, "deg")) *degrees = v;
    else if (is_unit(unit, "rad")) *degrees = v * 180.0 / 3.14159265358979323846;
    else if (is_unit(unit, "turn")) *degrees = v * 360.0;
    else if (is_unit(unit, "grad")) *degrees = v * 0.9;
    else if (unit.empty() && v == 0) *degrees = 0;
    else return false;
    return true;
}

bool css_time(std::string_view text, double* seconds) {
    text = trim(text);
    std::string_view unit;
    double v = 0;
    if (leading_number(text, &v, &unit)) {
        if (is_unit(unit, "ms")) v /= 1000;
        else if (!is_unit(unit, "s") && !(unit.empty() && v == 0)) return false;
        *seconds = v;
        return true;
    }
    if (text.empty() || text.back() != ')') return false;
    // The calculator knows no times, so they go in as numbers of seconds.
    std::string plain;
    bool any = false;
    for (size_t i = 0; i < text.size();) {
        const char c = text[i];
        const bool digit = (c >= '0' && c <= '9') || (c == '.' && i + 1 < text.size() && text[i + 1] >= '0' && text[i + 1] <= '9');
        if (!digit) {
            // A name's own digits are not a number.
            do plain += text[i++];
            while (i < text.size() && (lower(c) >= 'a' && lower(c) <= 'z') &&
                   ((lower(text[i]) >= 'a' && lower(text[i]) <= 'z') || (text[i] >= '0' && text[i] <= '9')));
            continue;
        }
        const auto end = from_chars_double(text.data() + i, text.data() + text.size(), v);
        if (end.ec != std::errc()) return false;
        const size_t after = static_cast<size_t>(end.ptr - text.data());
        size_t stop = after;
        while (stop < text.size() && (lower(text[stop]) >= 'a' && lower(text[stop]) <= 'z')) ++stop;
        unit = text.substr(after, stop - after);
        const bool ms = is_unit(unit, "ms");
        if (ms || is_unit(unit, "s")) {
            plain += css_number_text(ms ? v / 1000 : v, 9);
            any = true;
        } else {
            plain.append(text.substr(i, stop - i));
        }
        i = stop;
    }
    return any && math_function(plain, CalcType::Number, seconds);
}

std::string css_number_text(double value, int decimals) {
    if (!std::isfinite(value)) return "0";
    const double scale = std::pow(10.0, decimals);
    char buf[352];
    if (std::fabs(value) * scale >= 9e15) {
        std::snprintf(buf, sizeof(buf), "%.0f", value);
        return buf;
    }
    const long long all = std::llround(std::fabs(value) * scale), unit = std::llround(scale);
    std::snprintf(buf, sizeof(buf), "%s%lld.%0*lld", value < 0 && all ? "-" : "", all / unit, decimals, all % unit);
    std::string text = buf;
    while (text.back() == '0') text.pop_back();
    if (text.back() == '.') text.pop_back();
    return text;
}

} // namespace weva
