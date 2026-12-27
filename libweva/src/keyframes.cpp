#include "weva/keyframes.h"
#include "weva/at_import.h"
#include "weva/css_properties.h"
#include "weva/keyword_resolver.h"
#include "weva/logical.h"
#include "weva/shorthand.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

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

// A keyframe selector: `from`, `to`, or a percentage. One rule may carry
// several -- `0%, 100% { ... }` is how a loop states its ends together.
bool parse_offset(std::string_view raw, double* out) {
    raw = trim(raw);
    if (iequals(raw, "from")) { *out = 0; return true; }
    if (iequals(raw, "to")) { *out = 1; return true; }
    if (raw.size() < 2 || raw.back() != '%') return false;
    raw.remove_suffix(1);
    if (raw.size() > 31) return false;
    char buf[32];
    std::memcpy(buf, raw.data(), raw.size());
    buf[raw.size()] = '\0';
    char* end = nullptr;
    const double v = std::strtod(buf, &end);
    if (end == buf || *end != '\0') return false;
    *out = v / 100.0;
    return true;
}

std::string_view first_list_item(std::string_view list) {
    int depth = 0;
    for (size_t i = 0; i < list.size(); ++i) {
        if (list[i] == '(') ++depth;
        else if (list[i] == ')') --depth;
        else if (list[i] == ',' && depth == 0) return list.substr(0, i);
    }
    return list;
}

bool calls(std::string_view value, std::string_view function) {
    for (size_t at = value.find('('); at != std::string_view::npos; at = value.find('(', at + 1))
        if (at >= function.size() && iequals(value.substr(at - function.size(), function.size()), function)) return true;
    return false;
}

bool depends_on_element(int property_id, std::string_view value) {
    return is_logical_property(property_id) || calls(value, "env") || calls(value, "light-dark") ||
           is_css_wide_keyword(trim(value));
}

void set_value(Keyframe* frame, int property_id, std::string_view text) {
    for (KeyframeValue& value : frame->values)
        if (value.property_id == property_id) { value.text = text; return; }
    frame->values.push_back({property_id, std::string(text)});
}

// Keeps a frame's declarations, and their values as long as those stand on
// their own. Returns false when one needs the element.
bool read_frame(const StyleRule& rule, Keyframe* frame) {
    const auto& registry = CssPropertyRegistry::instance();
    frame->source_url = rule.source_url;
    std::vector<ShorthandLonghand> longhands;
    bool complete = true;
    for (const Declaration& written : rule.declarations) {
        if (written.important) continue;
        if (iequals(std::string_view(written.property).substr(0, 9), "animation")) {
            Easing easing;
            const std::string_view first = first_list_item(written.value_text);
            if (iequals(written.property, "animation-timing-function") && parse_easing(first, &easing))
                frame->easing = easing;
            continue;
        }
        const bool custom = CssPropertyRegistry::is_custom_property(written.property);
        if (custom || contains_substitution(written.value_text)) {
            complete = complete && custom;
            frame->declarations.push_back(written);
            continue;
        }
        std::string value = written.value_text;
        resolve_stylesheet_value_urls(&value, rule.source_url);
        longhands.clear();
        if (!expand_shorthand(written.property, value, &longhands)) longhands.push_back({written.property, value});
        for (const ShorthandLonghand& longhand : longhands) {
            const int id = registry.id_of(longhand.property);
            if (id == kCustomPropertyId) continue;
            complete = complete && !depends_on_element(id, longhand.value);
            set_value(frame, id, longhand.value);
            frame->declarations.emplace_back();
            frame->declarations.back().property = std::string(longhand.property);
            frame->declarations.back().value_text = longhand.value;
        }
    }
    return complete;
}

}   // namespace

void index_keyframe_properties(KeyframeAnimation* animation) {
    auto& properties = animation->properties;
    properties.clear();
    for (const Keyframe& frame : animation->frames)
        for (const KeyframeValue& value : frame.values)
            if (std::find(properties.begin(), properties.end(), value.property_id) == properties.end())
                properties.push_back(value.property_id);
}

bool parse_keyframes_rule(const GenericAtRule& at, KeyframeAnimation* out) {
    if (!out || !iequals(at.name, "keyframes")) return false;
    const std::string_view name = trim(at.prelude);
    if (name.empty()) return false;

    KeyframeAnimation animation;
    animation.name = std::string(name);
    for (const RulePtr& nested : at.nested_rules) {
        if (!nested || nested->kind() != RuleKind::Style) continue;
        Keyframe frame;
        if (!read_frame(static_cast<const StyleRule&>(*nested), &frame)) animation.per_element = true;
        for (const std::string& selector : static_cast<const StyleRule&>(*nested).selectors) {
            double offset = 0;
            if (!parse_offset(selector, &offset)) continue;
            animation.frames.push_back(frame);
            animation.frames.back().offset = std::clamp(offset, 0.0, 1.0);
        }
    }
    if (animation.frames.empty()) return false;
    std::stable_sort(animation.frames.begin(), animation.frames.end(),
                     [](const Keyframe& a, const Keyframe& b) { return a.offset < b.offset; });
    index_keyframe_properties(&animation);
    *out = std::move(animation);
    return true;
}

void collect_keyframes(const Stylesheet& sheet, std::map<std::string, KeyframeAnimation>* out) {
    if (!out) return;
    for (const RulePtr& rule : sheet.rules) {
        if (!rule || rule->kind() != RuleKind::At) continue;
        KeyframeAnimation animation;
        if (parse_keyframes_rule(static_cast<const GenericAtRule&>(*rule), &animation))
            (*out)[animation.name] = std::move(animation);
    }
}

bool keyframe_value_at(const KeyframeAnimation& animation, int property_id, double progress,
                       const Easing& easing, std::string_view underlying, std::string* out) {
    if (!out) return false;
    const Keyframe* before = nullptr;
    const Keyframe* after = nullptr;
    std::string_view from = underlying, to = underlying;
    for (const Keyframe& f : animation.frames) {
        // A frame that does not mention the property does not bound it. CSS
        // Animations L1 §3: the value comes from the nearest frames that DO,
        // which is what lets `50% { opacity: .4 }` sit among frames that only
        // set a colour.
        for (const KeyframeValue& value : f.values) {
            if (value.property_id != property_id) continue;
            // Of several frames at one offset the last counts.
            if (f.offset <= progress) { before = &f; from = value.text; }
            else if (!after || f.offset == after->offset) { after = &f; to = value.text; }
        }
    }
    if (!before && !after) return false;
    const double start = before ? before->offset : 0, end = after ? after->offset : 1;
    if (start >= end) { *out = std::string(from); return true; }
    const Easing& curve = before && before->easing ? *before->easing : easing;
    return interpolate_property(property_id, from, to, curve((progress - start) / (end - start)), out);
}

}   // namespace weva
