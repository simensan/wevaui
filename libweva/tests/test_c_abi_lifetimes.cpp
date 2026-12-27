// What a document may still point at between two calls. The box tree outlives
// the page it was built from until the next update, and input, tooling and
// host callbacks all run in that gap; most of these need the sanitizer build
// to fail loudly.
#include "check.h"
#include "weva_c.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace {
struct Page {
    weva_document_t d = nullptr;
    Page(const char* css, const char* html) {
        weva_config c{};
        c.viewport_width = 400;
        c.viewport_height = 300;
        c.use_user_agent_stylesheet = 1;
        d = weva_document_create(&c);
        weva_document_add_css(d, css, std::strlen(css));
        weva_document_load_html(d, html, std::strlen(html));
        weva_document_update(d, 0);
    }
    ~Page() { weva_document_destroy(d); }
    Page(const Page&) = delete;
    Page& operator=(const Page&) = delete;
    weva_element_t at(const char* selector) const { return weva_document_query(d, selector); }
    double height(const char* selector) const {
        double x = 0, y = 0, w = 0, h = 0;
        weva_element_bounds(d, at(selector), &x, &y, &w, &h);
        return h;
    }
    std::string value(const char* selector) const {
        char buf[256] = {};
        weva_element_value(d, at(selector), buf, sizeof buf);
        return buf;
    }
    std::string diagnostics() const {
        char buf[4096] = {};
        weva_document_css_diagnostics(d, buf, sizeof buf);
        return buf;
    }
    void key(int k, int down) const { weva_document_key(d, k, 0, down); }
    // The visible text, run by run, read through the views the ABI hands out.
    std::string text() const {
        std::vector<weva_box> boxes(weva_document_boxes(d, nullptr, 0));
        weva_document_boxes(d, boxes.data(), boxes.size());
        std::string out;
        for (const weva_box& b : boxes) if (b.kind == WEVA_BOX_TEXT) out.append(b.text, b.text_length);
        return out;
    }
};
void near(double got, double want) {
    if (!(std::fabs(got - want) < 0.01)) std::printf("got %g, want %g\n", got, want);
    CHECK(std::fabs(got - want) < 0.01);
}
const char* kLong = "a line of text that is far too long for the small buffer";
}

// A held key edits the field inside an update. The caret blinks on the same
// half second, so that very frame repaints the text the edit replaced.
void test_abi_key_repeat_edits_a_textarea() {
    Page p("textarea{width:300px;height:80px}", "<textarea id=f></textarea>");
    weva_element_set_value(p.d, p.at("#f"), kLong);
    weva_document_set_focus(p.d, p.at("#f"));
    weva_document_update(p.d, 0);
    weva_document_set_key_repeat(p.d, 0.5, 0.03);
    p.key(WEVA_KEY_BACKSPACE, 1);
    weva_document_update(p.d, 0);
    weva_document_update(p.d, 0.6);
    const std::string left = p.value("#f");
    CHECK(left.size() < std::strlen(kLong) - 1);
    CHECK(p.text() == left);
}

// A repeated arrow looks up a line, which needs layout. That lookup ran an
// update inside the update and swallowed what the outer one had found.
void test_abi_key_repeat_keeps_other_changes() {
    Page p("#a{height:20px}#a.big{height:60px}#b{color:red}#b:hover{color:blue}",
           "<div id=a></div><div id=b>label</div><textarea id=f></textarea>");
    weva_element_set_value(p.d, p.at("#f"), "one\ntwo\nthree\nfour\nfive");
    weva_document_set_focus(p.d, p.at("#f"));
    weva_document_update(p.d, 0);
    weva_document_set_key_repeat(p.d, 0.5, 0.03);
    p.key(WEVA_KEY_UP, 1);
    weva_document_update(p.d, 0.1);
    weva_element_set_attribute(p.d, p.at("#a"), "class", "big");
    weva_element_set_text(p.d, p.at("#b"), "another label, longer than the small buffer");
    weva_document_update(p.d, 0.6);
    near(p.height("#a"), 60);
    CHECK(p.text().find("another label") != std::string::npos);
}

// A held key belongs to the control that had the focus when it went down.
void test_abi_key_repeat_stops_when_focus_moves() {
    Page p("", "<input id=a value=abcdefgh><input id=b value=abcdefgh>");
    weva_document_set_focus(p.d, p.at("#a"));
    p.key(WEVA_KEY_END, 1);
    weva_document_set_key_repeat(p.d, 0.5, 0.03);
    p.key(WEVA_KEY_BACKSPACE, 1);
    weva_document_set_focus(p.d, p.at("#b"));
    weva_document_update(p.d, 2);
    CHECK(p.value("#a") == "abcdefg");
    CHECK(p.value("#b") == "abcdefgh");
    CHECK(!weva_document_needs_input_tick(p.d));
}

// Pointer input between an edit and the next update reads the boxes of the old
// value, and so does a tool that lists them.
void test_abi_text_is_readable_after_it_changed() {
    Page p("textarea{width:300px;height:80px}", "<textarea id=f></textarea><p id=t>{{name}}</p>");
    struct Source {
        const char* name = "the first name, longer than the small buffer";
        static size_t read(void* user, const char*, char* out, size_t capacity, int* found) {
            const char* v = static_cast<Source*>(user)->name;
            const size_t n = std::strlen(v);
            *found = 1;
            if (capacity) std::snprintf(out, capacity, "%s", v);
            return n;
        }
    } names;
    weva_binding_source source{};
    source.value = Source::read;
    source.user = &names;
    weva_document_set_binding_source(p.d, &source);
    weva_document_refresh_bindings(p.d);
    weva_element_set_value(p.d, p.at("#f"), kLong);
    weva_document_update(p.d, 0);
    const std::string before = p.text();
    std::vector<weva_box> boxes(weva_document_boxes(p.d, nullptr, 0));
    weva_document_boxes(p.d, boxes.data(), boxes.size());

    weva_element_set_value(p.d, p.at("#f"), "another value that does not fit the small buffer");
    names.name = "the second name, which does not fit either";
    CHECK(weva_document_refresh_bindings(p.d) == 1);
    weva_document_set_pointer(p.d, 60, 20, 1);
    weva_document_set_pointer(p.d, 60, 20, 0);
    CHECK(p.text() == before);
    std::string held;
    for (const weva_box& b : boxes) if (b.kind == WEVA_BOX_TEXT) held.append(b.text, b.text_length);
    CHECK(held == before);

    const char* reloaded = "<textarea id=f></textarea><p id=t>a paragraph the reload brought with it</p>";
    CHECK(weva_document_reload_html(p.d, reloaded, std::strlen(reloaded)) == WEVA_OK);
    CHECK(!p.text().empty());
    CHECK(weva_document_update(p.d, 0) == WEVA_OK);
    CHECK(p.text().find("the reload brought") != std::string::npos);
}

void test_abi_tooltip_leaves_no_boxes_behind() {
    Page p("#a{width:100px;height:40px}", "<div id=a title='a tooltip longer than the small buffer'>x</div>");
    weva_document_set_pointer(p.d, 10, 10, 0);
    weva_document_update(p.d, 0.7);
    weva_document_update(p.d, 0);
    CHECK(p.text().find("a tooltip") != std::string::npos);
    weva_document_set_pointer(p.d, 300, 200, 0);
    CHECK(p.text().find("a tooltip") == std::string::npos);
    CHECK(weva_document_layout_dump(p.d, "page", nullptr, 0) > 0);
    weva_document_element_at_devtools(p.d, 25, 30);
}

// The list of default buttons is only kept while a sheet asks for :default.
void test_abi_default_button_outlives_its_form() {
    const char* with = "button:default{color:red}";
    Page p(with, "<div id=w><div><form><button>go</button></form></div></div><p>rest</p>");
    weva_document_set_css(p.d, "p{color:blue}", 13);
    weva_element_remove(p.d, p.at("#w"));
    weva_document_update(p.d, 0);
    weva_document_set_css(p.d, with, std::strlen(with));
    CHECK(weva_document_update(p.d, 0) == WEVA_OK);
}

// A reader that calls back in, as a loading screen might, while a sheet is
// being replaced.
void test_abi_host_callbacks_cannot_change_the_page() {
    Page p("div{color:red}", "<div id=a><p id=t>{{x}}</p><p>{{x}}</p><p>{{x}}</p></div>");
    struct Host {
        weva_document_t d;
        weva_status update = WEVA_OK, html = WEVA_OK, remove = WEVA_OK, css = WEVA_OK;
        int refreshed = -1;
        void call() {
            update = weva_document_update(d, 0);
            html = weva_element_set_html(d, weva_document_query(d, "#a"), "<b>x</b>", 8);
            remove = weva_element_remove(d, weva_document_query(d, "#t"));
            css = weva_document_set_css(d, "div{}", 5);
            refreshed = weva_document_refresh_bindings(d);
            weva_document_set_binding_source(d, nullptr);
        }
        bool refused() const {
            return update == WEVA_ERR_INVALID_STATE && html == WEVA_ERR_INVALID_STATE &&
                   remove == WEVA_ERR_INVALID_STATE && css == WEVA_ERR_INVALID_STATE && refreshed == 0;
        }
        static size_t asset(void* user, const char*, uint8_t* out, size_t capacity) {
            static_cast<Host*>(user)->call();
            const char* css = "div{color:blue}";
            if (out && capacity >= std::strlen(css)) std::memcpy(out, css, std::strlen(css));
            return std::strlen(css);
        }
        static size_t value(void* user, const char*, char* out, size_t capacity, int* found) {
            static_cast<Host*>(user)->call();
            *found = 1;
            if (capacity > 1) std::memcpy(out, "v", 2);
            return 1;
        }
    } host{p.d};
    weva_document_set_asset_reader(p.d, Host::asset, &host);
    const char* css = "@import 'b.css';";
    CHECK(weva_document_set_css(p.d, css, std::strlen(css)) == WEVA_OK);
    CHECK(host.refused());
    CHECK(weva_document_update(p.d, 0) == WEVA_OK);

    host.update = WEVA_OK;
    weva_binding_source source{};
    source.value = Host::value;
    source.user = &host;
    weva_document_set_binding_source(p.d, &source);
    CHECK(weva_document_refresh_bindings(p.d) == 3);
    CHECK(host.refused());
    CHECK(weva_document_update(p.d, 0) == WEVA_OK);
    CHECK(p.text() == "vvv");
}

// Resizing neither reads the inline sheets again nor reports them again, and a
// new page starts with a clean list.
void test_abi_missing_import_is_reported_once() {
    static int reads;
    reads = 0;
    weva_config c{};
    c.viewport_width = 400;
    c.viewport_height = 300;
    c.use_user_agent_stylesheet = 1;
    const auto d = weva_document_create(&c);
    weva_document_set_asset_reader(d, [](void*, const char* path, uint8_t* out, size_t capacity) -> size_t {
        if (!std::strstr(path, "found.css")) return 0;
        ++reads;
        const char* css = "@media (min-width:500px){p{height:70px}}";
        if (out && capacity >= std::strlen(css)) std::memcpy(out, css, std::strlen(css));
        return std::strlen(css);
    }, nullptr);
    const char* html = "<style>@import 'missing.css';@import 'found.css';</style>"
                       "<style media='(min-width:600px)'>p{height:90px}</style><p id=p>x</p>";
    weva_document_load_html(d, html, std::strlen(html));
    const auto height = [&] {
        double x = 0, y = 0, w = 0, h = 0;
        weva_document_update(d, 0);
        weva_element_bounds(d, weva_document_query(d, "#p"), &x, &y, &w, &h);
        return h;
    };
    const auto lines = [&] {
        std::string out(weva_document_css_diagnostics(d, nullptr, 0) + 1, '\0');
        weva_document_css_diagnostics(d, out.data(), out.size());
        size_t n = 0;
        for (size_t at = out.find("missing.css"); at != std::string::npos; at = out.find("missing.css", at + 1)) ++n;
        return n;
    };
    const double normal = height();
    const int first = reads;
    CHECK(lines() == 1);
    for (int w = 401; w < 450; ++w) weva_document_set_viewport(d, w, 300);
    near(height(), normal);
    weva_document_set_viewport(d, 550, 300);
    near(height(), 70);
    weva_document_set_viewport(d, 650, 300);
    near(height(), 90);
    weva_document_set_viewport(d, 400, 300);
    near(height(), normal);
    CHECK(reads == first);
    CHECK(lines() == 1);
    weva_document_load_html(d, "<p>other</p>", 12);
    CHECK(lines() == 0);
    weva_document_destroy(d);
}

void test_abi_ignores_times_and_offsets_that_are_not_numbers() {
    const double inf = std::numeric_limits<double>::infinity(), nan = std::numeric_limits<double>::quiet_NaN();
    Page p("#s{width:100px;height:100px;overflow:auto}#s div{height:1000px}"
           "@keyframes grow{from{height:10px}to{height:110px}}#a{animation:grow 1s linear forwards}",
           "<input id=f value=abcdefgh><div id=s><div></div></div><div id=a></div>");
    weva_document_update(p.d, nan);
    weva_document_update(p.d, inf);
    weva_document_update(p.d, 0.5);
    near(p.height("#a"), 60);

    weva_document_set_focus(p.d, p.at("#f"));
    p.key(WEVA_KEY_END, 1);
    weva_document_set_key_repeat(p.d, 0.5, 0.1);
    p.key(WEVA_KEY_BACKSPACE, 1);
    weva_document_update_with_input_time(p.d, 0, inf);
    weva_document_update_with_input_time(p.d, 0, nan);
    CHECK(p.value("#f") == "abcdefg");
    weva_document_update_with_input_time(p.d, 0, 0.55);
    CHECK(p.value("#f") == "abcdef");
    p.key(WEVA_KEY_BACKSPACE, 0);

    double sx = 0, sy = 0, sw = 0, sh = 0;
    weva_element_bounds(p.d, p.at("#s"), &sx, &sy, &sw, &sh);
    const auto offset = [&] {
        double x = 0, y = 0;
        weva_document_update(p.d, 0);
        weva_element_scroll(p.d, p.at("#s"), &x, &y, nullptr, nullptr);
        return y;
    };
    weva_document_scroll(p.d, sx + 5, sy + 5, 0, nan);
    weva_document_scroll(p.d, sx + 5, sy + 5, inf, inf);
    weva_element_set_scroll(p.d, p.at("#s"), nan, nan);
    CHECK(std::isfinite(offset()));
    weva_element_set_scroll(p.d, p.at("#s"), 0, 0);
    near(offset(), 0);
    weva_document_scroll(p.d, sx + 5, sy + 5, 0, 30);
    near(offset(), 30);
}
