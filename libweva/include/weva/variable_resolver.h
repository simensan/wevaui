#pragma once
#include "weva/computed_style.h"

#include <string>
#include <string_view>

// Ports Runtime/Css/Cascade/VariableResolver.cs — var() substitution with
// fallbacks and CSS Custom Properties L1 §3.1 cycle handling.

namespace weva {

// Substitutes every var() in `value` against `style`'s custom properties.
//
// Returns false when the declaration becomes "invalid at computed-value time"
// (§3): a var() that resolves to nothing and has no usable fallback taints the
// WHOLE declaration, and the cascade must then drop it so the property falls
// back to its inherited or initial value. That is why this reports a bool
// rather than just returning a best-effort string — silently substituting an
// empty string would leave a syntactically broken declaration in place.
bool resolve_variables(std::string_view value, const ComputedStyle& style,
                       std::string* resolved);

// Computes the custom properties `style` itself declares (CSS Variables §2.3):
// a var() in one is substituted on the element that declares it, and what a
// descendant inherits is the result. An invalid one becomes empty, which hides
// the inherited value it replaced. Past a limit on their text, and on how long
// a chain of names is, the rest keep their var() until something uses them.
void resolve_own_variables(ComputedStyle* style);

// CSS Color Adjustment 1 §3.2 light-dark(): replaces every light-dark(a, b)
// in `value` with `a` under a light scheme and `b` under a dark one, nested
// calls included. Returns true when the text changed. A call with anything
// but two top-level arguments is left as written, so the value fails to
// parse later instead of picking a branch at random.
bool resolve_light_dark(std::string_view value, bool dark, std::string* resolved);

} // namespace weva
