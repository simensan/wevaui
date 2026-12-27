#pragma once
#include <string>
#include <string_view>

// Numbers out of CSS text and back, for the readers that work on text rather
// than on a parsed value. A value may be a token or a math function such as
// calc(), and never depends on the process locale. Each returns false and
// leaves `out` alone when the text is something else.

namespace weva {

bool css_number(std::string_view text, double* out);
// 50% is 0.5.
bool css_number_or_percentage(std::string_view text, double* out);
// A function's result is rounded. Values past an int's range are its limits.
bool css_integer(std::string_view text, int* out);
// In degrees. The one angle without a unit is 0.
bool css_angle(std::string_view text, double* degrees);
// In seconds. The one time without a unit is 0, as this engine always took it.
bool css_time(std::string_view text, double* seconds);

// At most `decimals` of them, no trailing zeros and no exponent.
std::string css_number_text(double value, int decimals = 4);

} // namespace weva
