#include "check.h"
#include "weva/animation.h"
#include "weva/css_number.h"

#include <climits>
#include <clocale>
#include <cmath>
#include <string>

using namespace weva;

namespace {
constexpr double kNone = -12345;
bool near(double a, double b) { return std::fabs(a - b) < 1e-9; }
double read(bool (*reader)(std::string_view, double*), std::string_view text) {
    double v = kNone;
    const bool ok = reader(text, &v);
    CHECK(ok || v == kNone);
    return v;
}
int integer(std::string_view text) {
    int v = -12345;
    css_integer(text, &v);
    return v;
}
}   // namespace

void test_css_number() {
    CHECK(near(read(css_number, " +1.5 "), 1.5) && near(read(css_number, "-.5e1"), -5));
    CHECK(near(read(css_number, "calc(1 + 2 * 3)"), 7) && near(read(css_number, "min(4, 2)"), 2));
    for (const char* bad : {"", "+", "+-1", "1px", "50%", "1 2", "auto", "calc(1px)", "calc(1 +)", "inf", "nan", "0x10", ")"})
        CHECK(read(css_number, bad) == kNone);

    CHECK(near(read(css_number_or_percentage, "50%"), 0.5) && near(read(css_number_or_percentage, "2"), 2));
    CHECK(near(read(css_number_or_percentage, "calc(50% + 25%)"), 0.75));
    CHECK(read(css_number_or_percentage, "50%%") == kNone && read(css_number_or_percentage, "5px") == kNone);

    CHECK(integer("-3") == -3 && integer("calc(3 / 2)") == 2 && integer("calc(-3 / 2)") == -1);
    CHECK(integer("99999999999") == INT_MAX && integer("-99999999999") == INT_MIN);
    CHECK(integer("1.5") == -12345 && integer("1e3") == -12345 && integer("auto") == -12345);

    CHECK(near(read(css_angle, "0.25TURN"), 90) && near(read(css_angle, "100grad"), 90));
    CHECK(near(read(css_angle, "3.141592653589793rad"), 180) && near(read(css_angle, "-10deg"), -10));
    CHECK(near(read(css_angle, "calc(45deg * 2 - 0.25turn)"), 0) && near(read(css_angle, "0"), 0));
    CHECK(read(css_angle, "5") == kNone && read(css_angle, "calc(10% + 5deg)") == kNone);

    CHECK(near(read(css_time, "250ms"), 0.25) && near(read(css_time, "1.5S"), 1.5) && near(read(css_time, "0"), 0));
    CHECK(near(read(css_time, "calc(3 * 100ms)"), 0.3) && near(read(css_time, "calc(-1 * (300ms + .2s))"), -0.5));
    CHECK(near(read(css_time, "max(1s, 1200ms)"), 1.2));
    CHECK(read(css_time, "5") == kNone && read(css_time, "calc(5)") == kNone && read(css_time, "calc(5px)") == kNone);

    CHECK(css_number_text(0) == "0" && css_number_text(-0.00001) == "0" && css_number_text(1.5) == "1.5");
    CHECK(css_number_text(-0.25) == "-0.25" && css_number_text(1.99999) == "2" && css_number_text(10) == "10");
    CHECK(css_number_text(0.0625, 3) == "0.063" && css_number_text(1e30).size() == 31);
    CHECK(css_number_text(NAN) == "0");
}

// Half the world writes 0,5. A host that sets its process locale must not
// change what a stylesheet says.
void test_css_number_ignores_the_locale() {
    const std::string before = std::setlocale(LC_NUMERIC, nullptr);
    const char* set = nullptr;
    for (const char* name : {"de_DE.UTF-8", "de_DE.utf8", "de-DE", "fr_FR.UTF-8", "nb_NO.UTF-8"})
        if (!set) set = std::setlocale(LC_NUMERIC, name);
    if (!set) std::printf("test_css_number_ignores_the_locale: no such locale here, checked in the C one\n");
    CHECK(near(read(css_number, "0.5"), 0.5) && near(read(css_angle, "0.5turn"), 180));
    CHECK(css_number_text(0.5) == "0.5");
    std::string out;
    CHECK(interpolate_css("0.5px", "1px", 0.5, &out) && out == "0.75px");
    double seconds = 0;
    CHECK(parse_time_seconds("0.5s", &seconds) && near(seconds, 0.5));
    std::setlocale(LC_NUMERIC, before.c_str());
}
