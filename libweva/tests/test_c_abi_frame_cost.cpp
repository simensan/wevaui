// What a small change may redo. Each case makes one ordinary HUD change and
// checks two things: the frame equals the same page built from nothing, and
// the header at the top, which the change cannot reach, kept its draws.
#include "check.h"
#include "frame_compare.h"

#include <algorithm>
#include <cstring>
#include <functional>

namespace {
const std::string kHeader = "<header><b>Health</b><i></i><i></i></header>";
// Every letter a case may write, so both documents pack them in one order.
const std::string kLetters = "<footer>abcdefghijklmnopqrstuvwxyz 0123456789 AHLT</footer>";
const std::string kHeaderCss =
    "html,body{margin:0;font-size:12px}header{height:30px;overflow:hidden;background:#123;color:#fff}"
    "i{display:block;width:20px;height:4px;background:#f80}";

struct Live {
    std::string html, css;
    weva_document_t d;
    std::vector<std::function<void(weva_document_t)>> applied;
    Live(const std::string& rules, const std::string& body)
        : html(kHeader + body + kLetters), css(kHeaderCss + rules) {
        const auto c = config();
        d = weva_document_create(&c);
        weva_document_add_css(d, css.data(), css.size());
        weva_document_load_html(d, html.data(), html.size());
        CHECK(weva_document_update(d, 0) == WEVA_OK);
    }
    ~Live() { weva_document_destroy(d); }
    Live(const Live&) = delete;
    Live& operator=(const Live&) = delete;

    // The versions of the draws that lie inside the header.
    std::vector<uint64_t> header() const {
        size_t count = 0;
        const weva_draw* draws = weva_document_draws(d, &count);
        const uint64_t* versions = weva_document_draw_versions(d, &count);
        std::vector<uint64_t> out;
        for (size_t i = 0; i < count; ++i) {
            const auto* v = draws[i].vertices;
            if (draws[i].vertex_count && std::all_of(v, v + draws[i].vertex_count,
                    [](const weva_vertex& p) { return p.y < 31; })) out.push_back(versions[i]);
        }
        return out;
    }
    // Applies one change; `keeps` is whether the header must keep its draws.
    void step(const char* name, const std::function<void(weva_document_t)>& change, bool keeps = true) {
        const auto before = header();
        CHECK(before.size() >= 3);
        change(d);
        applied.push_back(change);
        CHECK(weva_document_update(d, 0) == WEVA_OK);
        const Frame want = build(html.c_str(), css.c_str(), [&](weva_document_t fresh) {
            for (const auto& c : applied) c(fresh);
        });
        const Frame got = capture(d);
        if (got != want) std::printf("%s: %s\n", name, got.diff(want).c_str());
        CHECK(got == want);
        if (keeps && header() != before) std::printf("%s: the header was painted again\n", name);
        if (keeps) CHECK(header() == before);
    }
};
std::function<void(weva_document_t)> attribute(const char* target, const char* name, const char* value) {
    return [=](weva_document_t d) { weva_element_set_attribute(d, weva_document_query(d, target), name, value); };
}
std::function<void(weva_document_t)> style(const char* target, const char* property, const char* value) {
    return [=](weva_document_t d) { weva_element_set_style(d, weva_document_query(d, target), property, value); };
}
std::function<void(weva_document_t)> text(const char* target, const char* value) {
    return [=](weva_document_t d) { weva_element_set_text(d, weva_document_query(d, target), value); };
}
std::function<void(weva_document_t)> scroll(const char* target, double y) {
    return [=](weva_document_t d) { weva_element_set_scroll(d, weva_document_query(d, target), 0, y); };
}
uint64_t styles_computed(weva_document_t d) {
    weva_stats s{};
    weva_document_stats(d, &s);
    return s.cascade_elements;
}
const char* kList =
    "<div id=list><div id=top>Title</div><p id=l1>one</p><p>two</p><p>three</p><p>four</p><p>five</p>"
    "<div id=inner><p>six</p><p id=l7>seven</p><p>eight</p></div><p>nine</p><p>ten</p></div>"
    "<div id=clock>12</div>"
    "<ul><li>a</li><li>b</li><li>c</li><li>d</li><li>e</li><li>f</li><li>g</li><li>h</li><li>i</li><li>j</li></ul>";
const char* kListCss =
    "#list{height:80px;overflow:auto;background:#222}p{margin:0;height:20px;background:#345}"
    "#inner{height:40px;overflow:auto;transform:translateX(4px)}#clock{height:16px;width:60px;background:#432}";
}  // namespace

// A pinned box that appears only later, on a page that had none when it was
// first painted, is pinned at once and not after the first scroll.
void test_abi_sticky_box_appears_later() {
    Live p("#panel{display:none}#panel.on{display:block}#list{height:80px;overflow:auto}"
           "p{margin:0;height:60px;background:#345}#bar{position:sticky;bottom:0;height:10px;background:#f00}",
           "<div id=panel><div id=list><p></p><p></p><div id=bar></div></div></div>");
    p.step("panel opens", attribute("#panel", "class", "on"), false);
    double x = 0, y = 0, w = 0, h = 0;
    weva_element_bounds(p.d, weva_document_query(p.d, "#bar"), &x, &y, &w, &h);
    CHECK(y == 100);   // 30 of header + 80 of list - its own 10

    const std::string other = kHeader + "<div id=list><p></p><p></p><div id=bar></div></div>";
    Live q(p.css.substr(kHeaderCss.size()), "<p>no pinned box here</p>");
    weva_document_load_html(q.d, other.data(), other.size());
    CHECK(weva_document_update(q.d, 0) == WEVA_OK);
    weva_element_bounds(q.d, weva_document_query(q.d, "#bar"), &x, &y, &w, &h);
    CHECK(y == 100);
}

void test_abi_scrolling_repaints_only_what_scrolled() {
    for (const char* top : {"", "#top{position:sticky;top:0;background:#080}"}) {
        Live p(std::string(kListCss) + top, kList);
        p.step("scroll", scroll("#list", 30));
        p.step("a label elsewhere", text("#clock", "13"));
        p.step("a label inside", text("#l1", "uno"));
        p.step("scroll the inner list", scroll("#inner", 15));
        p.step("a label in the inner list", text("#l7", "sept"));
        p.step("scroll on", scroll("#list", 75));
        p.step("a label elsewhere again", text("#clock", "14"));
        p.step("back to the top", scroll("#list", 0));
        p.step("the inner list too", scroll("#inner", 0));
        p.step("content of the list grows", style("#l1", "height", "44px"), false);
        p.step("after growing", scroll("#list", 40));
        p.step("past the end", scroll("#list", 5000));
    }
    // Through the wheel, which moves the offset between two updates.
    Live p(kListCss, kList);
    const auto before = p.header();
    weva_document_scroll(p.d, 20, 60, 0, 25);
    CHECK(weva_document_update(p.d, 0) == WEVA_OK);
    double y = 0;
    weva_element_scroll(p.d, weva_document_query(p.d, "#list"), nullptr, &y, nullptr, nullptr);
    CHECK(y == 25);
    CHECK(p.header() == before);
    CHECK(capture(p.d) == build(p.html.c_str(), p.css.c_str(), scroll("#list", 25)));
}

void test_abi_sticky_box_keeps_updates_small() {
    Live p(std::string(kListCss) + "#top{position:sticky;top:0;background:#080}", kList);
    p.step("a label elsewhere", text("#clock", "13"));
    p.step("a label beside the pinned box", text("#l1", "uno"));
    p.step("scroll", scroll("#list", 30));
    p.step("the pinned box itself", text("#top", "Heading"));
    p.step("its offset", style("#top", "top", "7px"), false);
    p.step("it lets go", style("#top", "position", "static"), false);
}

// A custom property is only what var() makes of it.
void test_abi_custom_property_changes_only_what_reads_it() {
    Live p("#bar{height:20px;--pct:0.5;--w:40px;background:#222}"
           "#fill{height:8px;opacity:var(--pct);width:var(--w);background:#0f0}"
           "#dot{height:6px}#dot::after{content:'';display:block;height:4px;width:9px;background:var(--tint,#00f)}"
           "#label{height:14px}",
           "<div id=bar><div id=fill></div></div><div id=dot></div><div id=label>text</div>");
    p.step("read by nothing", style("#bar", "--unused", "3"));
    p.step("paint only", style("#bar", "--pct", "0.25"));
    weva_element_change changes[8];
    size_t n = weva_document_changed_elements(p.d, changes, 8);
    for (size_t i = 0; i < std::min<size_t>(n, 8); ++i) CHECK(changes[i].kind == WEVA_CHANGE_PAINT);
    CHECK(n == 1);
    p.step("a pseudo-element's colour", style("#dot", "--tint", "#f0f"));
    p.step("layout", style("#bar", "--w", "70px"));
    p.step("removed", style("#bar", "--w", nullptr));
    p.step("set on a child", style("#fill", "--w", "33px"));
    p.step("on the page", style("body", "--pct", "0.9"));
    p.step("as an attribute", attribute("#bar", "style", "--pct: 1; --w: 12px"));
}

// A fixed box without a width takes its content's, whatever the box around it
// says: a longer label inside must widen it.
void test_abi_fixed_box_follows_its_label() {
    Live p(".holder{width:200px}#tip{position:fixed;left:10px;top:120px;background:#060}"
           "#tip p,#fit p{margin:0;height:14px}#fit{width:fit-content;background:#006}",
           "<div class=holder><div id=tip><p id=a>ab</p></div></div>"
           "<div id=fit><p id=b>ab</p></div><ul><li>a</li><li>b</li><li>c</li><li>d</li><li>e</li></ul>");
    p.step("longer", text("#a", "abcdef"), false);
    p.step("shorter", text("#a", "a"), false);
    p.step("longer, sized to fit", text("#b", "abcdef"), false);
}

// Many small labels ticking in one frame are many small layouts.
void test_abi_many_labels_change_at_once() {
    std::string body = "<div id=grid>";
    for (int i = 0; i < 40; ++i) body += "<div class=cell><span id=c" + std::to_string(i) + ">10</span></div>";
    body += "</div>";
    for (int i = 0; i < 40; ++i) body += "<p>row</p>";
    Live p("#grid{width:400px;height:100px}.cell{float:none;width:200px;height:4px;padding:1px;font-size:3px;"
           "overflow:hidden;background:#333}p{margin:0;height:4px}", body);
    p.step("forty labels", [](weva_document_t d) {
        for (int i = 0; i < 40; ++i)
            weva_element_set_text(d, weva_document_query(d, ("#c" + std::to_string(i)).c_str()), "011");
    });
    p.step("forty edges", [](weva_document_t d) {
        for (int i = 0; i < 40; ++i)
            weva_element_set_style(d, weva_document_query(d, ("#c" + std::to_string(i)).c_str()), "padding-left", "3px");
    });
}

// A letter not seen before is added to the glyph texture. The letters already
// there stay where they are, so what was drawn with them is still right.
void test_abi_new_letter_keeps_the_rest() {
    Live p("#chat{height:20px;width:200px;background:#222}", "<div id=chat>hello</div>");
    size_t count = 0;
    const weva_draw* draws = weva_document_draws(p.d, &count);
    std::vector<uint64_t> kept;
    for (size_t i = 0; i < count; ++i)
        if (!draws[i].texture_id) kept.push_back(weva_document_draw_versions(p.d, &count)[i]);
    p.step("new letters", text("#chat", "hello XYZ"), false);
    draws = weva_document_draws(p.d, &count);
    size_t still = 0;
    for (size_t i = 0; i < count; ++i) {
        const uint64_t version = weva_document_draw_versions(p.d, &count)[i];
        still += std::count(kept.begin(), kept.end(), version);
        size_t textures = 0;
        const weva_texture* t = weva_document_textures(p.d, &textures);
        if (draws[i].texture_id) CHECK(std::any_of(t, t + textures, [&](const weva_texture& at) {
            return at.id == draws[i].texture_id; }));
    }
    CHECK(still >= kept.size() - 1);   // all but the chat line's own background
    p.step("letters seen before", text("#chat", "XYZ hello"), false);
}

// Two styles on one element, one on another and a label: each is restyled
// alone, not with everything below it.
void test_abi_several_writes_restyle_only_their_elements() {
    std::string body = "<div id=world>";
    for (int i = 0; i < 300; ++i) body += "<u><s></s></u>";
    body += "</div><div id=side><s></s><s></s></div><div id=label>10</div>";
    Live p("#world,#side{height:20px;overflow:hidden}#world:has(em){color:red}u+u{color:#888}", body);
    const auto write = [](weva_document_t d) {
        weva_element_set_style(d, weva_document_query(d, "#world"), "left", "4px");
        weva_element_set_style(d, weva_document_query(d, "#world"), "transform", "translateX(3px)");
        weva_element_set_style(d, weva_document_query(d, "#side"), "background", "#0a0");
        weva_element_set_text(d, weva_document_query(d, "#label"), "11");
    };
    const uint64_t before = styles_computed(p.d);
    p.step("four writes", write, false);
    CHECK(styles_computed(p.d) - before <= 3);
    // Something its descendants inherit still reaches them.
    const uint64_t between = styles_computed(p.d);
    p.step("an inherited value", style("#world", "font-size", "9px"), false);
    CHECK(styles_computed(p.d) - between >= 600);
    // A local write beside a real change below it hides nothing.
    p.step("a change below", [](weva_document_t d) {
        weva_element_set_style(d, weva_document_query(d, "#side"), "opacity", "0.5");
        weva_element_set_attribute(d, weva_document_query(d, "#side s"), "style", "display:block;height:3px;background:red");
    }, false);
}

// The pointer search skips a branch in which everything ignores the pointer.
// `pointer-events` inherits and only repaints, so whoever changes it, and
// however, the answer has to follow in the same frame.
void test_abi_pointer_events_change_is_felt_at_once() {
    const std::string html = "<div id=hud><p id=panel><b id=slot></b></p><button id=button></button></div>";
    const std::string css = "html,body{margin:0}#hud,.off{pointer-events:none}.on{pointer-events:auto}"
        "#panel{margin:0;width:100px;height:40px}#slot{display:block;width:20px;height:20px}"
        "#button{display:block;width:50px;height:20px}@keyframes wake{from,to{pointer-events:auto}}"
        ".waking{animation:wake 1s 1}.later{transition:pointer-events 1s allow-discrete;pointer-events:auto}";
    const auto c = config();
    weva_document_t d = weva_document_create(&c);
    weva_document_add_css(d, css.data(), css.size());
    weva_document_load_html(d, html.data(), html.size());
    const auto id = [&](const char* target) { return weva_document_query(d, target); };
    // What lies under the slot and under the button, after `dt` seconds.
    const auto expect = [&](const char* name, double dt, const char* slot, const char* button) {
        CHECK(weva_document_update(d, dt) == WEVA_OK);
        const auto at = [&](double x, double y, const char* want) {
            const weva_element_t got = weva_document_element_at(d, x, y);
            const bool same = *want ? got == id(want) : got != id("#slot") && got != id("#panel") && got != id("#button");
            if (!same) std::printf("%s: element %u at %g,%g instead of '%s'\n", name, got, x, y, want);
            CHECK(same);
        };
        at(5, 5, slot);
        at(5, 45, button);
    };
    const auto put = [&](const char* target, const char* value) {
        weva_element_set_attribute(d, id(target), "class", value);
    };
    expect("all off", 0, "", "");
    put("#button", "on");
    expect("the button on", 0, "", "#button");
    weva_element_set_style(d, id("#panel"), "pointer-events", "auto");
    expect("the panel on, its slot inherits", 0, "#slot", "#button");
    put("#slot", "off");
    expect("the slot off", 0, "#panel", "#button");
    weva_element_set_style(d, id("#panel"), "pointer-events", "");
    put("#slot", "");
    expect("the panel off again", 0, "", "#button");
    put("#hud", "on");
    weva_element_set_style(d, id("#hud"), "pointer-events", "auto");
    expect("the whole HUD on", 0, "#slot", "#button");
    weva_element_set_style(d, id("#hud"), "pointer-events", "");
    put("#hud", "");
    expect("the whole HUD off", 0, "", "#button");
    put("#panel", "waking");
    expect("an animation turns it on", 0.1, "#slot", "#button");
    expect("and it ends", 2, "", "#button");
    // New boxes in a branch that was all off.
    const char* more = "<b id=slot class=on></b>";
    weva_element_set_html(d, id("#panel"), more, std::strlen(more));
    expect("a new slot that is on", 0, "#slot", "#button");
    weva_document_destroy(d);
}
