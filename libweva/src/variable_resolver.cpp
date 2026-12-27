#include "weva/variable_resolver.h"

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace weva {

namespace {

constexpr int kMaxDepth = 32;
// The longest substituted value, as Chrome's CSSVariableData::kMaxVariableBytes.
constexpr std::size_t kMaxSubstitutionBytes = std::size_t{2} << 20;
// All the text one value may substitute along the way, invalid parts included.
constexpr std::size_t kMaxTotalBytes = 8 * kMaxSubstitutionBytes;
// The same for the custom properties of one element, whose results are kept.
constexpr std::size_t kMaxOwnBytes = std::size_t{256} << 10;

bool starts_with_ci(std::string_view s, std::size_t at, std::string_view needle) {
    if (at + needle.size() > s.size()) return false;
    for (std::size_t i = 0; i < needle.size(); ++i) {
        char a = s[at + i], b = needle[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + 32);
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + 32);
        if (a != b) return false;
    }
    return true;
}

std::size_t find_matching_paren(std::string_view s, std::size_t open) {
    int depth = 0;
    char quote = '\0';
    for (std::size_t i = open; i < s.size(); ++i) {
        char c = s[i];
        if (quote != '\0') {
            if (c == '\\' && i + 1 < s.size()) { ++i; continue; }
            if (c == quote) quote = '\0';
            continue;
        }
        if (c == '"' || c == '\'') { quote = c; continue; }
        if (c == '(') ++depth;
        else if (c == ')') {
            --depth;
            if (depth == 0) return i;
        }
    }
    return std::string_view::npos;
}

std::string trim(std::string_view s) {
    auto ws = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
    };
    std::size_t b = 0, e = s.size();
    while (b < e && ws(s[b])) ++b;
    while (e > b && ws(s[e - 1])) --e;
    return std::string(s.substr(b, e - b));
}

// Splits `--name, fallback` at the FIRST top-level comma; the fallback may
// itself contain commas and nested functions.
void split_var_args(std::string_view inside, std::string* name, std::string* fallback,
                    bool* has_fallback) {
    int depth = 0;
    char quote = '\0';
    for (std::size_t i = 0; i < inside.size(); ++i) {
        char c = inside[i];
        if (quote != '\0') {
            if (c == '\\' && i + 1 < inside.size()) { ++i; continue; }
            if (c == quote) quote = '\0';
            continue;
        }
        if (c == '"' || c == '\'') { quote = c; continue; }
        if (c == '(') ++depth;
        else if (c == ')') --depth;
        else if (c == ',' && depth == 0) {
            *name = std::string(inside.substr(0, i));
            *fallback = std::string(inside.substr(i + 1));
            *has_fallback = true;
            return;
        }
    }
    *name = std::string(inside);
    fallback->clear();
    *has_fallback = false;
}

bool has_var(std::string_view s) {
    for (std::size_t i = 0; i + 4 <= s.size(); ++i) {
        if (starts_with_ci(s, i, "var(")) return true;
    }
    return false;
}

struct Resolver {
    // A custom property whose own value holds a var(). Each is substituted once
    // and remembered: with every one of thirty names using the one before it
    // twice, substituting at each use is 2^30 times, and nothing stops that
    // when the results are empty or invalid.
    struct Name {
        bool open = true;     // its value is being substituted now
        bool cyclic = false;
        bool valid = false;
        std::string value;
    };

    const ComputedStyle& style;
    const std::size_t max_bytes;
    std::map<std::string, Name> names;
    std::vector<Name*> open;
    std::size_t substituted = 0;
    bool limited = false;   // something was too deep or too long

    // Returns false to mean "invalid at computed-value time" — the C# uses a
    // reference-equal sentinel string for this; a bool is clearer and cannot
    // leak to a caller as a real value.
    bool resolve(std::string_view value, int depth, std::string* out) {
        if (depth > kMaxDepth) { limited = true; return false; }
        // Fast path: nothing to substitute.
        if (!has_var(value)) { out->assign(value); return true; }

        std::string sb;
        sb.reserve(value.size());
        std::size_t i = 0;
        while (i < value.size()) {
            if (starts_with_ci(value, i, "var(")) {
                std::size_t paren = i + 3;
                std::size_t end = find_matching_paren(value, paren);
                if (end == std::string_view::npos) {
                    // Unbalanced: emit the remainder verbatim, matching the C#.
                    sb.append(value.substr(i));
                    break;
                }
                std::string replacement;
                if (!resolve_var_call(value.substr(paren + 1, end - paren - 1), depth,
                                      &replacement)) {
                    // §3: one invalid var() taints the entire declaration.
                    return false;
                }
                // kMaxDepth bounds how deep references go, not how wide: each
                // of `--a1: var(--a0) var(--a0)` ... `--a30` doubles the text,
                // so thirty lines asked for a gigabyte per element. Past
                // Chrome's limit the value is invalid, as it is there.
                substituted += replacement.size();
                if (sb.size() + replacement.size() + (value.size() - end) > kMaxSubstitutionBytes ||
                    substituted > max_bytes) {
                    limited = true;
                    return false;
                }
                sb += replacement;
                i = end + 1;
                continue;
            }
            sb.push_back(value[i]);
            ++i;
        }
        *out = std::move(sb);
        return true;
    }

    // The substituted value of a custom property; false when it is unset or
    // invalid, which a use's own fallback may then replace.
    bool resolve_name(const std::string& name, int depth, std::string* out) {
        const std::string_view text = style.get(name);
        if (text.empty()) return false;
        if (!has_var(text)) { out->assign(text); return true; }

        const auto [entry, first] = names.try_emplace(name);
        Name& n = entry->second;
        if (first) {
            open.push_back(&n);
            n.valid = resolve(text, depth + 1, &n.value) && !n.cyclic;
            open.pop_back();
            n.open = false;
        } else if (n.open) {
            // §3.1: every name from the first use of this one to here is in
            // the cycle, and invalid whatever its value's fallbacks say.
            for (std::size_t i = open.size(); i-- > 0;) {
                open[i]->cyclic = true;
                if (open[i] == &n) break;
            }
        }
        if (!n.valid) return false;
        *out = n.value;
        return true;
    }

    bool resolve_var_call(std::string_view inside, int depth, std::string* out) {
        std::string raw_name, fallback;
        bool has_fallback = false;
        split_var_args(inside, &raw_name, &fallback, &has_fallback);
        // A first argument that is not a custom-property name is invalid too;
        // a fallback is honoured in either case.
        const std::string name = trim(raw_name);
        if (name.rfind("--", 0) == 0 && resolve_name(name, depth, out)) return true;
        if (!has_fallback || name.empty()) return false;
        std::string fb;
        if (!resolve(fallback, depth + 1, &fb)) return false;
        *out = trim(fb);
        return true;
    }
};

} // namespace

bool resolve_variables(std::string_view value, const ComputedStyle& style,
                       std::string* resolved) {
    Resolver r{style, kMaxTotalBytes, {}, {}};
    if (!r.resolve(value, 0, resolved)) return false;
    // An empty custom property leaves its spaces. Nothing but one is a value
    // of no property.
    *resolved = trim(*resolved);
    return !resolved->empty();
}

void resolve_own_variables(ComputedStyle* style) {
    // One resolver for all, reading the values as declared, so that names in a
    // cycle are all invalid whichever comes first.
    Resolver r{*style, kMaxOwnBytes, {}, {}};
    std::vector<std::pair<std::string, std::string>> resolved;
    for (const auto& [name, text] : style->custom_properties()) {
        if (!has_var(text)) continue;
        std::string value;
        if (!r.resolve_name(name, 0, &value)) value.clear();
        else if (value.empty()) value = " ";
        if (r.limited) break;
        resolved.emplace_back(name, std::move(value));
    }
    for (const auto& [name, value] : resolved) style->set(name, value);
}

namespace {
// Case-insensitive search for `light-dark(` starting at `from`; npos if none.
size_t find_light_dark(std::string_view s, size_t from) {
    static constexpr std::string_view kName = "light-dark(";
    for (size_t i = from; i + kName.size() <= s.size(); ++i) {
        bool hit = true;
        for (size_t k = 0; k < kName.size(); ++k) {
            char c = s[i + k];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c != kName[k]) { hit = false; break; }
        }
        if (!hit) continue;
        // `xlight-dark(` is some other identifier.
        if (i > 0) {
            const char b = s[i - 1];
            if ((b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') || b == '-' || b == '_') continue;
        }
        return i;
    }
    return std::string_view::npos;
}
} // namespace

bool resolve_light_dark(std::string_view value, bool dark, std::string* resolved) {
    std::string text(value);
    bool changed = false;
    size_t from = 0;
    // Bounded: every rewrite removes one call, and a branch can only carry
    // calls that were already inside the text.
    for (int guard = 0; guard < 64; ++guard) {
        const size_t start = find_light_dark(text, from);
        if (start == std::string::npos) break;
        const size_t open = start + 10;   // index of '('
        int depth = 0;
        size_t comma = std::string::npos, close = std::string::npos;
        int top_level_commas = 0;
        for (size_t i = open; i < text.size(); ++i) {
            const char c = text[i];
            if (c == '(') {
                ++depth;
            } else if (c == ')') {
                if (--depth == 0) { close = i; break; }
            } else if (c == ',' && depth == 1) {
                if (top_level_commas++ == 0) comma = i;
            }
        }
        if (close == std::string::npos || top_level_commas != 1) {
            // Malformed: skip past it and leave it for the value parser to
            // reject.
            from = open;
            continue;
        }
        const auto trim = [](std::string_view t) {
            while (!t.empty() && (t.front() == ' ' || t.front() == '\t' || t.front() == '\n' || t.front() == '\r')) t.remove_prefix(1);
            while (!t.empty() && (t.back() == ' ' || t.back() == '\t' || t.back() == '\n' || t.back() == '\r')) t.remove_suffix(1);
            return t;
        };
        const std::string_view light_arg = trim(std::string_view(text).substr(open + 1, comma - open - 1));
        const std::string_view dark_arg = trim(std::string_view(text).substr(comma + 1, close - comma - 1));
        if (light_arg.empty() || dark_arg.empty()) { from = open; continue; }
        const std::string pick(dark ? dark_arg : light_arg);
        text.replace(start, close - start + 1, pick);
        changed = true;
        from = start;   // the branch itself may hold a nested call
    }
    if (changed) *resolved = std::move(text);
    return changed;
}

} // namespace weva
