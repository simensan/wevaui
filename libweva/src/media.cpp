#include "weva/media.h"
#include "weva/box.h"
#include "weva/charconv_compat.h"
#include "weva/container_query.h"
#include "weva/css_calc.h"
#include "weva/css_properties.h"
#include "weva/css_value.h"
#include "weva/selector.h"

namespace weva {

namespace {

bool is_ws(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

std::string ascii_lower(std::string_view s) {
    std::string o(s);
    for (char& c : o) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return o;
}

std::string trim(std::string_view s) {
    std::size_t b = 0, e = s.size();
    while (b < e && is_ws(s[b])) ++b;
    while (e > b && is_ws(s[e - 1])) --e;
    return std::string(s.substr(b, e - b));
}

bool iequals(std::string_view a, std::string_view b) {
    return a.size() == b.size() && ascii_lower(a) == ascii_lower(b);
}

// Past the matching ')' of the '(' at `open`, or npos when it has none.
std::size_t skip_parens(std::string_view s, std::size_t open) {
    int depth = 0;
    char quote = '\0';
    for (std::size_t i = open; i < s.size(); ++i) {
        const char c = s[i];
        if (quote != '\0') {
            if (c == '\\') ++i;
            else if (c == quote) quote = '\0';
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '(') {
            ++depth;
        } else if (c == ')' && --depth == 0) {
            return i + 1;
        }
    }
    return std::string_view::npos;
}

// Conditions recurse once per level of parentheses. Deeper than this, as in
// ContainerSizeQuery, they do not apply.
bool nested_too_deep(std::string_view s) {
    int depth = 0;
    for (char c : s) {
        if (c == '(' && ++depth > 64) return true;
        if (c == ')') --depth;
    }
    return false;
}

std::string_view take_word(std::string_view* s) {
    std::size_t n = 0;
    while (n < s->size()) {
        const char c = (*s)[n];
        const bool word = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                          c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80;
        if (!word) break;
        ++n;
    }
    const std::string_view word = s->substr(0, n);
    s->remove_prefix(n);
    return word;
}

void skip_ws(std::string_view* s) {
    while (!s->empty() && is_ws(s->front())) s->remove_prefix(1);
}

QueryTruth invert(QueryTruth v) {
    if (v == QueryTruth::Unknown) return v;
    return v == QueryTruth::True ? QueryTruth::False : QueryTruth::True;
}

// `a and b`; `a or b` is not (not a and not b).
QueryTruth both(QueryTruth a, QueryTruth b) {
    if (a == QueryTruth::False || b == QueryTruth::False) return QueryTruth::False;
    return a == QueryTruth::True && b == QueryTruth::True ? QueryTruth::True : QueryTruth::Unknown;
}

// The grammar @media and @supports share: `not <operand>`, or operands joined
// by `and` or by `or`, never by both. An operand is a parenthesised condition,
// or something only the at-rule can judge: `leaf(name, text)` gets the text
// inside `(...)` with an empty name, or that of the function `name(...)`.
// False when `s` is not a condition, which differs from one that is unknown.
template <class Leaf>
bool evaluate_condition(std::string_view s, bool allow_or, const Leaf& leaf, QueryTruth* out) {
    const auto operand = [&](QueryTruth* value) {
        skip_ws(&s);
        const std::string_view name = take_word(&s);
        if (s.empty() || s.front() != '(') return false;
        const std::size_t end = skip_parens(s, 0);
        if (end == std::string_view::npos) return false;
        const std::string_view inner = s.substr(1, end - 2);
        s.remove_prefix(end);
        if (!name.empty() || !evaluate_condition(inner, true, leaf, value)) *value = leaf(name, inner);
        return true;
    };
    skip_ws(&s);
    std::string_view rest = s;
    if (iequals(take_word(&rest), "not") && !rest.empty() && is_ws(rest.front())) {
        s = rest;
        if (!operand(out)) return false;
        *out = invert(*out);
        skip_ws(&s);
        return s.empty();
    }
    if (!operand(out)) return false;
    std::string_view joined;
    for (skip_ws(&s); !s.empty(); skip_ws(&s)) {
        const std::string_view word = take_word(&s);
        if (joined.empty()) joined = word;
        const bool is_and = iequals(word, "and");
        if (!iequals(word, joined) || !(is_and || (allow_or && iequals(word, "or"))) ||
            s.empty() || !is_ws(s.front())) return false;
        QueryTruth next;
        if (!operand(&next)) return false;
        *out = is_and ? both(*out, next) : invert(both(invert(*out), invert(next)));
    }
    return true;
}

std::vector<std::string_view> split_top_level_commas(std::string_view s) {
    std::vector<std::string_view> out;
    int depth = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '(') ++depth;
        else if (s[i] == ')') --depth;
        else if (s[i] == ',' && depth == 0) {
            out.push_back(s.substr(start, i - start));
            start = i + 1;
        }
    }
    out.push_back(s.substr(start));
    return out;
}

// A length in pixels, or a plain number.
bool feature_value(std::string_view text, const MediaContext& ctx, bool length, double* out) {
    CssParseError err;
    const CssValuePtr v = parse_css_value(trim(text), &err);
    if (!v) return false;
    if (v->kind() == CssValueKind::Number) {
        *out = static_cast<const CssNumber&>(*v).value;
        return !length || *out == 0;
    }
    LengthContext lc;
    lc.viewport_width_px = ctx.viewport_width_px;
    lc.viewport_height_px = ctx.viewport_height_px;
    lc.dpi_pixels_per_inch = ctx.dpi_pixels_per_inch;
    if (!length) return false;
    if (v->kind() == CssValueKind::Length) return static_cast<const CssLength&>(*v).to_pixels(lc, out);
    if (v->kind() != CssValueKind::Calc) return false;
    const auto& calc = static_cast<const CssCalc&>(*v);
    return calc.expression && calc_classify(*calc.expression) == CalcType::Length &&
           calc.evaluate(lc, out, nullptr);
}

// `1.5dppx`, `2x`, `96dpi` and `38dpcm`, in dots per inch.
bool resolution_value(std::string_view text, double* out) {
    const std::string v = trim(text);
    const char* end = v.data() + v.size();
    const auto number = from_chars_double(v.data(), end, *out);
    if (number.ec != std::errc{}) return false;
    const std::string_view unit(number.ptr, static_cast<std::size_t>(end - number.ptr));
    if (unit == "dppx" || unit == "x") *out *= 96;
    else if (unit == "dpcm") *out *= 2.54;
    else if (unit != "dpi") return false;
    return true;
}

bool is_range_feature(std::string_view name) {
    return name == "width" || name == "height" || name == "aspect-ratio" || name == "resolution";
}

QueryTruth truth(bool v) { return v ? QueryTruth::True : QueryTruth::False; }

// `op` is "<", "<=", ">", ">=" or "=", with the feature on its left.
QueryTruth compare_feature(std::string_view name, std::string_view op, std::string_view value,
                           const MediaContext& ctx) {
    double actual = 0, expected = 0;
    if (name == "width" || name == "height") {
        actual = name == "width" ? ctx.viewport_width_px : ctx.viewport_height_px;
        if (!feature_value(value, ctx, true, &expected)) return QueryTruth::Unknown;
    } else if (name == "aspect-ratio") {
        double denominator = 1;
        const std::size_t slash = value.find('/');
        if (!feature_value(value.substr(0, slash), ctx, false, &expected) ||
            (slash != std::string_view::npos &&
             !feature_value(value.substr(slash + 1), ctx, false, &denominator)) ||
            denominator == 0 || ctx.viewport_height_px == 0) return QueryTruth::Unknown;
        actual = ctx.viewport_width_px / ctx.viewport_height_px;
        expected /= denominator;
    } else if (name == "resolution") {
        actual = ctx.dpi_pixels_per_inch;
        if (!resolution_value(value, &expected)) return QueryTruth::Unknown;
    } else {
        return QueryTruth::Unknown;
    }
    if (op == "<") return truth(actual < expected);
    if (op == "<=") return truth(actual <= expected);
    if (op == ">") return truth(actual > expected);
    if (op == ">=") return truth(actual >= expected);
    return truth(actual == expected);
}

std::string_view mirrored(std::string_view op) {
    if (op == "<") return ">";
    if (op == "<=") return ">=";
    if (op == ">") return "<";
    if (op == ">=") return "<=";
    return op;
}

// `(width > 1px)`, `(1px < width)` and `(1px < width <= 2px)`.
QueryTruth evaluate_range(std::string_view s, const MediaContext& ctx) {
    std::string part[3];
    std::string_view op[2];
    int parts = 0;
    for (;; ++parts) {
        const std::size_t at = s.find_first_of("<>=");
        part[parts] = trim(s.substr(0, at));
        if (at == std::string_view::npos) break;
        if (parts == 2) return QueryTruth::Unknown;
        const std::size_t length = s[at] != '=' && s.substr(at + 1, 1) == "=" ? 2 : 1;
        op[parts] = s.substr(at, length);
        s.remove_prefix(at + length);
    }
    if (parts == 2) {
        if (op[0] == "=" || op[0].front() != op[1].front()) return QueryTruth::Unknown;
        return both(compare_feature(part[1], mirrored(op[0]), part[0], ctx),
                    compare_feature(part[1], op[1], part[2], ctx));
    }
    if (is_range_feature(part[0])) return compare_feature(part[0], op[0], part[1], ctx);
    return compare_feature(part[1], mirrored(op[0]), part[0], ctx);
}

// One `(feature)`, `(feature: value)` or range, lowercased. A feature or value
// this engine does not know is unknown, so neither it nor its negation applies.
QueryTruth evaluate_feature(std::string_view text, const MediaContext& ctx) {
    const std::size_t colon = text.find(':');
    if (colon == std::string_view::npos && text.find_first_of("<>=") != std::string_view::npos)
        return evaluate_range(text, ctx);

    std::string name = trim(text.substr(0, colon));
    if (colon == std::string_view::npos) {
        if (name == "width") return truth(ctx.viewport_width_px != 0);
        if (name == "height") return truth(ctx.viewport_height_px != 0);
        if (name == "orientation" || name == "aspect-ratio" || name == "resolution" ||
            name == "prefers-color-scheme") return QueryTruth::True;
        if (name == "prefers-reduced-motion") return truth(ctx.prefers_reduced_motion);
        if (name == "hover" || name == "any-hover") return truth(ctx.hover == HoverCapability::Hover);
        if (name == "pointer" || name == "any-pointer") return truth(ctx.pointer != PointerCapability::None);
        return QueryTruth::Unknown;
    }

    const std::string value = trim(text.substr(colon + 1));
    std::string_view op = "=";
    if (name.rfind("min-", 0) == 0) op = ">=";
    else if (name.rfind("max-", 0) == 0) op = "<=";
    if (op != "=") name.erase(0, 4);
    if (is_range_feature(name)) return compare_feature(name, op, value, ctx);
    if (op != "=") return QueryTruth::Unknown;

    const auto either = [&](std::string_view yes, std::string_view no, bool now) {
        return value == yes ? truth(now) : value == no ? truth(!now) : QueryTruth::Unknown;
    };
    if (name == "orientation")
        return either("landscape", "portrait", ctx.orientation() == Orientation::Landscape);
    if (name == "prefers-color-scheme") return either("dark", "light", ctx.color_scheme == ColorScheme::Dark);
    if (name == "prefers-reduced-motion") return either("reduce", "no-preference", ctx.prefers_reduced_motion);
    if (name == "hover" || name == "any-hover")
        return either("hover", "none", ctx.hover == HoverCapability::Hover);
    if (name == "pointer" || name == "any-pointer") {
        if (value == "none") return truth(ctx.pointer == PointerCapability::None);
        if (value == "coarse") return truth(ctx.pointer == PointerCapability::Coarse);
        if (value == "fine") return truth(ctx.pointer == PointerCapability::Fine);
    }
    return QueryTruth::Unknown;
}

// One query of the list, lowercased: a condition, or
// `[not | only]? <media type> [and <condition without or>]?`.
bool evaluate_single_query(std::string_view s, const MediaContext& ctx) {
    const auto feature = [&](std::string_view name, std::string_view text) {
        return name.empty() ? evaluate_feature(text, ctx) : QueryTruth::Unknown;
    };
    QueryTruth result;
    if (evaluate_condition(s, true, feature, &result)) return result == QueryTruth::True;

    skip_ws(&s);
    std::string_view type = take_word(&s);
    const bool negated = type == "not";
    if (negated || type == "only") {
        skip_ws(&s);
        type = take_word(&s);
    }
    if (type.empty() || type == "not" || type == "only" || type == "and" || type == "or") return false;
    result = truth(type == "all" || (type == "screen" && ctx.type == MediaType::Screen) ||
                   (type == "print" && ctx.type == MediaType::Print));
    skip_ws(&s);
    if (!s.empty()) {
        QueryTruth condition;
        if (take_word(&s) != "and" || s.empty() || !is_ws(s.front()) ||
            !evaluate_condition(s, false, feature, &condition)) return false;
        result = both(result, condition);
    }
    return (negated ? invert(result) : result) == QueryTruth::True;
}

// CSS Conditional 4 §6.1: `selector(<complex-selector>)` is supported when the
// selector parses.
bool supports_selector(std::string_view text) {
    CompiledSelector compiled;
    SelectorParseError error;
    return parse_selector(trim(text), &compiled, &error);
}

bool supports_declaration(std::string_view inner) {
    const auto colon = inner.find(':');
    if (colon == std::string_view::npos) return false;
    const std::string prop = ascii_lower(trim(inner.substr(0, colon)));
    const std::string value = trim(inner.substr(colon + 1));
    // Supported means: we know the property AND we can parse the value.
    // A custom property is always "supported" per the spec, empty or not.
    if (CssPropertyRegistry::is_custom_property(prop)) return true;
    if (prop.empty() || value.empty()) return false;
    if (CssPropertyRegistry::instance().id_of(prop) == kCustomPropertyId) return false;
    CssParseError err;
    auto parsed = parse_css_value(value, &err);
    if (!parsed) return false;
    if (prop == "display") {
        const auto lower = ascii_lower(value);
        if (lower == "initial" || lower == "inherit" || lower == "unset" ||
            lower == "revert" || lower == "revert-layer" ||
            parsed->kind() == CssValueKind::VariableReference) return true;
        if (parsed->kind() == CssValueKind::FunctionCall) {
            const auto& call = static_cast<const CssFunctionCall&>(*parsed);
            if (call.name == "var" && !call.arguments.empty()) {
                const auto& argument = *call.arguments.front();
                std::string_view name;
                if (argument.kind() == CssValueKind::Keyword)
                    name = static_cast<const CssKeyword&>(argument).name;
                else if (argument.kind() == CssValueKind::Identifier)
                    name = static_cast<const CssIdentifier&>(argument).name;
                return name.size() > 2 && name.substr(0, 2) == "--";
            }
        }
        DisplayKind display;
        return try_parse_display(value, &display);
    }
    return true;
}

} // namespace

bool evaluate_media_query(std::string_view query, const MediaContext& ctx) {
    const std::string s = ascii_lower(trim(query));
    if (s.empty()) return true;   // `@media { }` applies
    if (nested_too_deep(s)) return false;
    // A comma-separated list is an OR.
    for (const std::string_view part : split_top_level_commas(s)) {
        if (evaluate_single_query(part, ctx)) return true;
    }
    return false;
}

bool evaluate_supports(std::string_view condition) {
    // What this engine does not know is unsupported, not unknown: unlike in
    // @media, its negation holds.
    const auto supported = [](std::string_view name, std::string_view text) {
        if (name.empty()) return truth(supports_declaration(text));
        return truth(iequals(name, "selector") && supports_selector(text));
    };
    QueryTruth result;
    return !nested_too_deep(condition) && evaluate_condition(condition, true, supported, &result) &&
           result == QueryTruth::True;
}

} // namespace weva
