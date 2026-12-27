// Exercise the older Apple/Android libc++ path on every build host.
#define WEVA_CHARCONV_FALLBACK 1
#include "weva/charconv_compat.h"
#include "check.h"
#include <clocale>
#include <limits>

namespace {
void round_trips() {
    struct Case { double value; const char* text; };
    const Case cases[] = {{0, "0"}, {-0.0, "-0"}, {10, "10"}, {30, "30"},
        {120, "120"}, {-120, "-120"}, {10000, "10000"}, {1000000, "1e+06"},
        {1.25, "1.25"}, {0.0001, "1e-04"}, {0.00001, "1e-05"}};
    for (const auto& entry : cases) {
        char text[64];
        auto result = weva::to_chars_double(text, text + sizeof(text), entry.value);
        CHECK(result.ec == std::errc{});
        CHECK_EQ(std::string(text, result.ptr), entry.text);
        char exact[64];
        auto fits = weva::to_chars_double(exact, exact + std::strlen(entry.text), entry.value);
        CHECK(fits.ec == std::errc{});
        auto short_buffer = weva::to_chars_double(exact, exact + std::strlen(entry.text) - 1, entry.value);
        CHECK(short_buffer.ec == std::errc::value_too_large);
    }
    for (double value : {1.2345678901234567, std::numeric_limits<double>::min(),
                         std::numeric_limits<double>::max(), std::numeric_limits<double>::denorm_min()}) {
        char text[64];
        auto result = weva::to_chars_double(text, text + sizeof(text), value);
        CHECK(result.ec == std::errc{});
        double parsed = 0;
        auto read = weva::from_chars_double(text, result.ptr, parsed);
        CHECK(read.ec == std::errc{} && read.ptr == result.ptr && parsed == value);
    }
    char text[64];
    auto precision = weva::to_chars_double(text, text + sizeof(text), 123.456, 3);
    CHECK(precision.ec == std::errc{});
    CHECK_EQ(std::string(text, precision.ptr), "123");
}

// A number ends where from_chars ends it, whatever the locale calls a point.
void reads_css_numbers() {
    struct Case { const char* text; double value; const char* number; };
    const Case cases[] = {{"0.5turn", 0.5, "0.5"}, {"-.25", -0.25, "-.25"}, {"1.5e1s", 15, "1.5e1"}, {"0,5", 0, "0"},
        {"1.2,3.4", 1.2, "1.2"}, {"7.", 7, "7."}, {"3px 0.5px", 3, "3"}, {"1.2.3", 1.2, "1.2"}, {"2e.5", 2, "2"},
        {"1\xD9\xAB" "5", 1, "1"}};
    for (const auto& c : cases) {
        double value = -1;
        const auto read = weva::from_chars_double(c.text, c.text + std::strlen(c.text), value);
        CHECK(read.ec == std::errc{} && value == c.value);
        CHECK_EQ(std::string(c.text, read.ptr), c.number);
    }
    for (const char* bad : {"", ".", ",5", "-", "+1", " 1", "px", "0x10", "\xD9\xAB" "5"}) {
        double value = -1;
        CHECK(weva::from_chars_double(bad, bad + std::strlen(bad), value).ec == std::errc::invalid_argument && value == -1);
    }
}
}  // namespace

int main() {
    round_trips();
    reads_css_numbers();
    // The same with a comma, and with a point of two bytes.
    const char* const locales[][3] = {{"de_DE.UTF-8", "de_DE.utf8", "de-DE"}, {"ps_AF.UTF-8", "ps_AF.utf8", "fa_IR.UTF-8"}};
    for (const auto& names : locales) {
        const char* set = nullptr;
        for (const char* name : names)
            if (!set) set = std::setlocale(LC_NUMERIC, name);
        std::printf("locale %s, decimal point %s\n", set ? set : "not here", std::localeconv()->decimal_point);
        round_trips();
        reads_css_numbers();
        std::setlocale(LC_NUMERIC, "C");
    }
    return wevatest::failures ? 1 : 0;
}
