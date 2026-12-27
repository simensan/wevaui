#pragma once
#include "weva/animation.h"
#include "weva/css_rule.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

// @keyframes, promoted from the generic at-rule the parser leaves them as.
//
// Nothing had to change in the parser: a deferred at-rule keeps its prelude
// and its body, and a keyframes body is exactly a list of style rules whose
// "selectors" are offsets. So this reads what is already there.

namespace weva {

struct KeyframeValue {
    int property_id = 0;
    std::string text;
};

struct Keyframe {
    double offset = 0;   // 0..1; `from` is 0 and `to` is 1
    // As written, but for expanded shorthands, and without what CSS ignores in
    // a frame: `!important` declarations and the animation properties.
    std::vector<Declaration> declarations;
    std::string source_url;
    // What they come to: physical longhands, each once.
    std::vector<KeyframeValue> values;
    // The frame's own animation-timing-function, for the interval after it.
    std::optional<Easing> easing;
};

struct KeyframeAnimation {
    std::string name;
    // Ascending by offset, so a lookup is a walk to the first one past `t`.
    std::vector<Keyframe> frames;
    // Every property any frame mentions, so a running animation knows what it
    // is responsible for without re-scanning.
    std::vector<int> properties;
    // Whether a value depends on the element: var(), attr(), `inherit`, a
    // logical side. CascadeEngine::resolve_keyframes then fills `values`.
    bool per_element = false;
};

// Fills `properties` from the frames' values.
void index_keyframe_properties(KeyframeAnimation* animation);

bool parse_keyframes_rule(const GenericAtRule& rule, KeyframeAnimation* out);

// Collects every @keyframes rule in a sheet. A later definition of the same
// name replaces an earlier one, as the cascade of the rule itself would.
void collect_keyframes(const Stylesheet& sheet,
                       std::map<std::string, KeyframeAnimation>* out);

// The value of a property at `progress` (0..1) through `animation`, or false
// when the animation does not touch that property at all.
//
// Interpolates between the surrounding frames that set it. The easing runs over
// that interval: the earlier frame's own, or else `easing`, the element's.
// `underlying` is the value without this animation, and stands in for a 0% or
// 100% frame that does not set the property (CSS Animations 1 §3).
bool keyframe_value_at(const KeyframeAnimation& animation, int property_id, double progress,
                       const Easing& easing, std::string_view underlying, std::string* out,
                       std::string_view current_color = {});

}   // namespace weva
