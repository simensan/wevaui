#include "check.h"
#include "weva_c.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// Boxes of small pages, each number read off Chrome for the same markup.
// Text is set at 20px in the built-in metrics: 10px a character, 20px a line.

namespace {

struct Expected { const char* id; double x, y, width, height; };

void check_boxes(const char* name, const std::string& body, const std::vector<Expected>& boxes) {
    weva_config cfg{};
    cfg.viewport_width = 800;
    cfg.viewport_height = 600;
    cfg.use_user_agent_stylesheet = 1;
    const weva_document_t d = weva_document_create(&cfg);
    const char css[] = "body{margin:0;font-size:20px;line-height:20px}i{display:block}";
    weva_document_add_css(d, css, std::strlen(css));
    weva_document_load_html(d, body.data(), body.size());
    CHECK(weva_document_update(d, 0) == WEVA_OK);
    for (const Expected& e : boxes) {
        double x = NAN, y = NAN, w = NAN, h = NAN;
        weva_element_bounds(d, weva_document_query(d, (std::string("#") + e.id).c_str()), &x, &y, &w, &h);
        const bool same = std::fabs(x - e.x) < 0.01 && std::fabs(y - e.y) < 0.01 &&
                          std::fabs(w - e.width) < 0.01 && std::fabs(h - e.height) < 0.01;
        if (!same)
            std::printf("%s #%s: %g %g %g %g, want %g %g %g %g\n", name, e.id, x, y, w, h, e.x, e.y,
                        e.width, e.height);
        CHECK(same);
    }
    weva_document_destroy(d);
}

} // namespace

// A percentage height needs a parent whose height does not come from its
// content. The height an earlier pass of the same layout left behind is the
// content's, however definite it looks.
void test_percentage_height_needs_a_definite_parent() {
    check_boxes("row item", "<div style='display:flex;width:300px;align-items:flex-start'>"
                "<div id=a style='flex:1'><div id=b style='height:50%'>text</div></div>"
                "<div style='flex:1'></div></div>",
                {{"a", 0, 0, 150, 20}, {"b", 0, 0, 150, 20}});
    check_boxes("row item that wraps", "<div style='display:flex;width:200px;align-items:flex-start'>"
                "<div id=a style='flex:1'><div id=b style='height:100%'>aaaa bbbb cccc</div></div>"
                "<div style='flex:1'></div></div>",
                {{"a", 0, 0, 100, 40}, {"b", 0, 0, 100, 40}});
    check_boxes("inline-block", "<div style='width:60px'><div id=a style='display:inline-block'>"
                "<div id=b style='height:50%'>aaaa bbbb cccc</div></div></div>",
                {{"a", 0, 0, 60, 60}, {"b", 0, 0, 60, 60}});
    check_boxes("absolute box", "<div style='position:relative;height:100px'>"
                "<div id=a style='position:absolute;top:0;left:0'><div id=b style='height:50%'>x</div>"
                "<i style='height:40px'></i></div></div>",
                {{"a", 0, 0, 10, 60}, {"b", 0, 0, 10, 20}});
    check_boxes("item of a column with only a min-height",
                "<div style='display:flex;flex-direction:column;min-height:200px'>"
                "<div id=a style='flex:1'><div id=b style='height:50%'>x</div></div></div>",
                {{"a", 0, 0, 800, 200}, {"b", 0, 0, 800, 20}});
    // Auto, so the bottom margin inside goes through to the outside, and an
    // empty one collapses altogether.
    check_boxes("margins", "<div><div id=a style='height:50%'><div style='margin-bottom:10px'>x</div></div>"
                "<div style='height:50%;margin:15px 0'></div><div id=c>y</div></div>",
                {{"a", 0, 0, 800, 20}, {"c", 0, 35, 800, 20}});
}

void test_percentage_height_of_a_definite_parent() {
    check_boxes("stretched to its own height", "<div style='display:flex'><div id=a>"
                "<div id=b style='height:50%'>xx</div><i style='height:60px'></i></div></div>",
                {{"a", 0, 0, 20, 80}, {"b", 0, 0, 20, 40}});
    check_boxes("column item at its own height",
                "<div style='display:flex;flex-direction:column;height:300px'><div id=a>"
                "<div id=b style='height:50%'>xx</div><i style='height:60px'></i></div></div>",
                {{"a", 0, 0, 800, 80}, {"b", 0, 0, 800, 40}});
    check_boxes("column item that hugs its content",
                "<div style='display:flex;flex-direction:column;height:300px;align-items:center'>"
                "<div id=a style='flex:1'><div id=b style='height:50%'>xx</div></div></div>",
                {{"a", 390, 0, 20, 300}, {"b", 390, 0, 20, 150}});
    check_boxes("through an inline and beside a block",
                "<div style='height:100px'><b>x<span id=a style='display:inline-block;height:50%;width:5px'>"
                "</span></b></div><div style='height:100px'>x<span id=b "
                "style='display:inline-block;height:20%;width:5px'></span><div>block</div></div>",
                {{"a", 10, 0, 5, 50}, {"b", 10, 100, 5, 20}});
    check_boxes("height from the aspect ratio", "<div style='width:200px;aspect-ratio:2'>"
                "<div id=a style='height:50%'></div></div>",
                {{"a", 0, 0, 200, 50}});
    // The area is a grid item's containing block, not the grid.
    check_boxes("grid items", "<div style='display:grid;height:200px;width:100px;grid-template-rows:50px 1fr'>"
                "<div id=a style='height:50%'></div><div id=b style='height:100%'></div></div>"
                "<div style='display:grid;width:100px;grid-template-columns:1fr 1fr'>"
                "<div id=c style='height:100%'>x</div><i style='height:60px'></i></div>",
                {{"a", 0, 0, 100, 25}, {"b", 0, 50, 100, 150}, {"c", 0, 200, 50, 60}});
}

// Text beside a block sits in a box of its own, which kept the height of the
// first of an item's two layouts.
void test_anonymous_block_follows_its_text() {
    check_boxes("anonymous block", "<div style='display:flex;width:200px'><div id=a style='flex:1'>"
                "aaaa bbbb cccc<div id=b>block</div></div><div style='flex:1'></div></div>",
                {{"a", 0, 0, 100, 60}, {"b", 0, 40, 100, 20}});
    // The text is an item of its own. The height it was stretched to once does
    // not count as a definite one the next time the row is measured.
    check_boxes("anonymous item", "<div style='display:flex'><div style='display:flex'><div>"
                "<div style='display:flex;height:50%'><div style='display:flex'><b id=a style='width:10px'></b>aa"
                "</div></div></div></div></div>", {{"a", 0, 0, 10, 10}});
}

// The bounds are part of the height that the contents are laid out against,
// and a minimum above the maximum wins.
void test_height_bounds_reach_the_contents() {
    check_boxes("dialog", "<div id=p style='height:90vh;max-height:300px;display:flex;flex-direction:column'>"
                "<i style='height:50px'></i><div id=a style='flex:1;overflow:auto'><i style='height:900px'></i>"
                "</div></div>",
                {{"p", 0, 0, 800, 300}, {"a", 0, 50, 800, 250}});
    for (const char* display : {"flex", "grid"})
        check_boxes(display, std::string("<div id=p style='height:50px;min-height:100px;align-items:center;display:") +
                    display + "'><i id=a style='width:10px;height:10px'></i></div>",
                    {{"p", 0, 0, 800, 100}, {"a", 0, 45, 10, 10}});
    check_boxes("percentage below a clamped height", "<div style='height:100px;max-height:60px'>"
                "<div id=a style='height:50%'></div></div>", {{"a", 0, 0, 800, 30}});
    check_boxes("minimum above the maximum",
                "<div id=a style='height:50px;min-height:100px;max-height:70px'></div>"
                "<div style='display:flex'><div id=b style='width:10px;min-height:100px;max-height:70px'></div></div>"
                "<div style='display:flex;flex-direction:column;min-height:100px;max-height:70px'>"
                "<div id=c style='flex:1'></div></div>"
                "<div style='display:grid;min-height:100px;max-height:70px'><div id=d></div></div>"
                "<div style='display:flex;min-height:100px;max-height:70px'><div id=e style='width:10px'></div></div>"
                "<div style='display:flex;flex-direction:column;height:150px'>"
                "<div id=f style='flex:1;min-height:100px;max-height:70px'></div></div>",
                {{"a", 0, 0, 800, 100}, {"b", 0, 100, 10, 100}, {"c", 0, 200, 800, 100},
                 {"d", 0, 300, 800, 100}, {"e", 0, 400, 10, 100}, {"f", 0, 500, 800, 100}});
    check_boxes("maximum below the padding", "<div id=a style='max-height:0;padding:10px;box-sizing:border-box'>"
                "</div>", {{"a", 0, 0, 800, 20}});
}

void test_percentage_height_bounds() {
    check_boxes("maximum", "<div style='height:400px;width:100px'><div id=a style='max-height:50%;overflow:auto'>"
                "<i style='height:900px'></i></div></div>", {{"a", 0, 0, 100, 200}});
    check_boxes("minimum", "<div style='height:400px;width:100px'><div id=a style='min-height:50%;display:flex;"
                "flex-direction:column'><div id=b style='flex:1'></div><i id=c style='height:10px'></i></div></div>",
                {{"a", 0, 0, 100, 200}, {"b", 0, 0, 100, 190}, {"c", 0, 190, 100, 10}});
    for (const char* display : {"flex", "grid"})
        check_boxes(display, std::string("<div style='height:400px;width:100px'><div id=a style='min-height:50%;"
                    "align-items:center;display:") + display + "'><i id=c style='width:10px;height:10px'></i>"
                    "</div></div>", {{"a", 0, 0, 100, 200}, {"c", 0, 95, 10, 10}});
    check_boxes("of an auto height", "<div style='width:100px'><div id=a style='min-height:50%;max-height:10%'>x</div>"
                "<div id=b style='height:calc(100% - 40px)'>x</div></div>",
                {{"a", 0, 0, 100, 20}, {"b", 0, 20, 100, 20}});
    check_boxes("calc", "<div style='height:400px;width:100px'><div id=a style='height:calc(100% - 40px);"
                "display:flex;flex-direction:column'><div id=b style='flex:1'></div><i id=c style='height:10px'></i>"
                "</div></div>", {{"a", 0, 0, 100, 360}, {"b", 0, 0, 100, 350}, {"c", 0, 350, 100, 10}});
    check_boxes("items", "<div style='display:flex;height:400px'><div id=a style='width:10px;min-height:50%;"
                "align-self:flex-start'></div><div id=b style='width:10px;max-height:50%'></div></div>"
                "<div style='display:grid;height:100px;align-items:start'><div id=c style='min-height:50%'></div></div>",
                {{"a", 0, 0, 10, 200}, {"b", 10, 0, 10, 200}, {"c", 0, 400, 800, 50}});
}

// A definite height gives the width of a box with an aspect ratio, also when
// the height is a percentage or was bounded.
void test_aspect_ratio_from_a_definite_height() {
    check_boxes("block", "<div style='width:300px;height:100px'><div id=a style='height:50%;aspect-ratio:2'></div>"
                "<div id=b style='height:50px;max-height:30px;aspect-ratio:2'></div></div>",
                {{"a", 0, 0, 100, 50}, {"b", 0, 50, 60, 30}});
    check_boxes("item and atom", "<div style='display:flex;width:300px;height:100px'>"
                "<div id=a style='height:50%;aspect-ratio:2'></div><div id=b style='height:100%;aspect-ratio:1'></div>"
                "</div><span id=c style='display:inline-block;height:40px;aspect-ratio:2'></span>",
                {{"a", 0, 0, 100, 50}, {"b", 100, 0, 100, 100}, {"c", 0, 100, 80, 40}});
}
