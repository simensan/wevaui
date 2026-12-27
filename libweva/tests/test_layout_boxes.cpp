#include "check.h"
#include "weva_c.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// Boxes of small pages, each number read off Chrome for the same markup.
// Text is set at 20px in the built-in metrics: 10px a character, 20px a line,
// of which an inline box takes 24 around the middle.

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

// An absolute or fixed box takes its percentages, its bounds and the space it
// may fill from its containing block, and its contents are laid out in the
// size that comes out.
void test_out_of_flow_sizes() {
    const std::string in = "<div style='position:relative;width:200px;height:100px'>";
    check_boxes("padding box", "<div style='position:relative;width:200px;padding:20px'>"
                "<div id=a style='position:absolute;top:0;left:0;width:100%;height:100%'></div>"
                "<i style='height:30px'></i></div>", {{"a", 0, 0, 240, 70}});
    check_boxes("viewport", "<div style='width:300px'><div id=a style='position:fixed;left:0;top:0;width:100%;"
                "height:50%'><i id=b style='width:50%;height:50%'></i></div></div>",
                {{"a", 0, 0, 800, 300}, {"b", 0, 0, 400, 150}});
    check_boxes("centred contents", "<div style='position:relative;width:200px'><i style='height:90px'></i>"
                "<div id=a style='position:absolute;top:0;left:0;width:100%;height:100%;display:flex;"
                "align-items:center'><i id=b style='width:10px;height:10px'></i></div></div>",
                {{"a", 0, 0, 200, 90}, {"b", 0, 40, 10, 10}});
    check_boxes("bounded between insets", in + "<div id=a style='position:absolute;left:0;right:0;top:5px;"
                "max-width:120px;margin:auto;height:20px'><i id=b style='height:5px'></i></div>"
                "<div id=c style='position:absolute;inset:0;max-height:40px;min-width:300px;margin:auto'></div>"
                "<div id=d style='position:absolute;left:0;top:0;bottom:0;width:50px;max-height:60%;display:flex;"
                "flex-direction:column'><div id=e style='flex:1'></div></div></div>",
                {{"a", 40, 5, 120, 20}, {"b", 40, 5, 120, 5}, {"c", 0, 30, 300, 40}, {"d", 0, 0, 50, 60},
                 {"e", 0, 0, 50, 60}});
    check_boxes("bounded content", in + "<div id=a style='position:absolute;left:0;top:0;width:100px;max-height:50%;"
                "overflow:auto'><i style='height:300px'></i></div><div id=b style='position:absolute;right:0;top:0;"
                "min-width:50%;min-height:50%;display:flex;align-items:center'>"
                "<i id=c style='width:5px;height:10px'></i></div></div>",
                {{"a", 0, 0, 100, 50}, {"b", 100, 0, 100, 50}, {"c", 100, 20, 5, 10}});
    check_boxes("one inset", in + "<div id=a style='position:absolute;left:50%;top:0;margin:0 10px'>"
                "aaaa aaaa aaaa</div><div id=b style='position:absolute;right:130px;bottom:0'>aaaa aaaa</div>"
                "<div id=c style='position:absolute;left:150px;top:0;width:fit-content'>aaaa aaaa</div></div>",
                {{"a", 110, 0, 80, 60}, {"b", 0, 60, 70, 40}, {"c", 150, 0, 50, 40}});
    check_boxes("no inset", in + "<div style='margin-left:120px'><div id=a style='position:absolute'>"
                "aaaa aaaa aaaa</div></div></div>", {{"a", 120, 0, 80, 60}});
    check_boxes("one auto margin", in + "<div id=a style='position:absolute;inset:0;margin-left:auto;"
                "margin-top:auto;width:50px;height:20px'></div></div>", {{"a", 150, 80, 50, 20}});
    check_boxes("percentage inside a percentage", in + "<div id=a style='position:absolute;right:0;bottom:0;"
                "width:50%;height:50%'><div id=b style='height:50%'></div></div></div>",
                {{"a", 100, 50, 100, 50}, {"b", 100, 50, 100, 25}});
    check_boxes("empty containing block", "<div style='position:relative;width:200px'>"
                "<div id=a style='position:absolute;left:0;top:0;height:100%'>x</div></div>", {{"a", 0, 0, 10, 0}});
    check_boxes("aspect ratio", in + "<div id=a style='position:absolute;height:50%;aspect-ratio:1'></div>"
                "<div id=b style='position:absolute;top:0;bottom:0;aspect-ratio:1'></div>"
                "<div id=c style='position:absolute;inset:0;aspect-ratio:1'></div></div>",
                {{"a", 0, 0, 50, 50}, {"b", 0, 0, 100, 100}, {"c", 0, 0, 200, 200}});
}

// Badges and tooltips are out-of-flow boxes inside text. The text runs on as
// if they were not there, and the inline boxes around them can hold them.
void test_out_of_flow_boxes_in_text() {
    const std::string in = "<div id=p style='width:200px;position:relative'>";
    const std::string at = "<b id=a style='position:absolute;";
    check_boxes("badge in a link", in + "<a>Shop" + at + "top:0;right:0'>3</b></a></div>",
                {{"p", 0, 0, 200, 20}, {"a", 190, 0, 10, 20}});
    check_boxes("badge on a relative link", in + "aa <a style='position:relative'>Shop" + at +
                "top:2px;right:-6px;width:12px;height:12px'></b></a> <b id=c>after</b></div>",
                {{"a", 64, 0, 12, 12}, {"c", 80, -2, 50, 24}});
    check_boxes("around a nested inline box", in + "<a style='position:relative'><b>aa</b> <b>bb" + at +
                "right:0;top:100%;width:8px;height:8px'></b></b> c</a></div>", {{"a", 62, 22, 8, 8}});
    check_boxes("filling its inline box", in + "x <a style='position:relative;padding:2px 6px;border:1px solid'>Shop" +
                at + "inset:0'></b></a></div>", {{"a", 21, -4, 52, 28}});
    check_boxes("static position", in + "aaa " + at + "'>x</b> bbb <b id=c>c</b></div>",
                {{"p", 0, 0, 200, 20}, {"a", 40, 0, 10, 20}, {"c", 80, -2, 10, 24}});
    check_boxes("static position in centred text", in + "<div style='text-align:center'>aaa " + at +
                "width:20px;height:5px'></b> bbb</div></div>", {{"p", 0, 0, 200, 20}, {"a", 105, 0, 20, 5}});
    check_boxes("static position without text", "<div style='width:200px;text-align:center'>" + at +
                "width:20px;height:5px'></b></div>", {{"a", 100, 0, 20, 5}});
    check_boxes("static position of a block", in + "aaa <div id=a style='position:absolute;width:10px;height:10px'>"
                "</div> bbb<div id=c>block</div> tail</div>",
                {{"p", 0, 0, 200, 60}, {"a", 0, 20, 10, 10}, {"c", 0, 20, 200, 20}});
    check_boxes("at a wrap", "<div id=p style='width:90px'>aaaa bbbb " + at + "width:20px;height:5px'></b> cccc</div>",
                {{"p", 0, 0, 90, 40}, {"a", 90, 0, 20, 5}});
    check_boxes("fixed", in + "aa " + at.substr(0, at.size() - 9) + "fixed;right:0;bottom:0'>x</b> bb</div>",
                {{"p", 0, 0, 200, 20}, {"a", 790, 580, 10, 20}});
    check_boxes("in an empty inline box", in + "<a id=c style='position:relative'>" + at +
                "left:4px;top:3px;width:8px;height:8px'></b></a></div>",
                {{"p", 0, 0, 200, 0}, {"c", 0, 0, 0, 0}, {"a", 4, 3, 8, 8}});
    check_boxes("intrinsic width", "<div style='display:flex'><div id=p>aaa" + at + "'>xxxxxxxxxx</b> b</div></div>",
                {{"p", 0, 0, 50, 20}, {"a", 30, 0, 100, 20}});
    check_boxes("after a margin", in + "<i style='height:10px;margin-bottom:20px'></i>"
                "<div id=a style='position:absolute;width:5px;height:5px'></div></div>", {{"a", 0, 30, 5, 5}});
}

void test_relative_inline_boxes() {
    check_boxes("offset", "<div style='width:200px'>aa <a id=a style='position:relative;top:5px;left:7px'>Shop "
                "<b id=b>bold</b></a> <b id=c>after</b></div>",
                {{"a", 37, 3, 90, 24}, {"b", 87, 3, 40, 24}, {"c", 130, -2, 50, 24}});
    check_boxes("nested", "<div style='width:200px'>a <a id=a style='position:relative;bottom:5px'>b"
                "<b id=b style='position:relative;left:10%'>c<img id=c style='width:10px;height:10px'></b></a></div>",
                {{"a", 20, -7, 30, 24}, {"b", 50, -7, 20, 24}});
    check_boxes("over lines", "<div style='width:60px'>aa <a style='position:relative;top:5px;right:3px'>bbbb "
                "<b id=b>cccc</b></a> <b id=c>e</b></div>", {{"b", -3, 43, 40, 24}, {"c", 50, 38, 10, 24}});
}

// Auto margins take the free space on both axes, before any alignment.
void test_auto_margins_on_the_cross_axis() {
    const std::string centred = "<div id=a style='margin:auto;width:100px;height:50px'></div></div>";
    check_boxes("row", "<div style='display:flex;width:300px;height:300px'>" + centred, {{"a", 100, 125, 100, 50}});
    check_boxes("grid", "<div style='display:grid;width:300px;height:300px'>" + centred, {{"a", 100, 125, 100, 50}});
    check_boxes("no free space", "<div style='display:flex;width:80px;height:30px'><div id=a style='margin:auto;"
                "flex:none;width:100px;height:50px'></div></div>", {{"a", 0, 0, 100, 50}});
    check_boxes("no free space in a grid", "<div style='display:grid;width:80px;height:30px'>" + centred,
                {{"a", 0, 0, 100, 50}});
    check_boxes("auto height", "<div style='display:flex'><div id=a style='margin:auto 0'>x</div>"
                "<div id=b style='margin-top:auto'>x</div><div id=c style='margin-bottom:auto'>x</div>"
                "<i style='height:100px'></i></div>", {{"a", 0, 40, 10, 20}, {"b", 10, 80, 10, 20}, {"c", 20, 0, 10, 20}});
    check_boxes("column", "<div style='display:flex;flex-direction:column;width:200px;height:200px'>"
                "<div id=a style='margin:0 auto'>aaa</div><div id=b style='margin-left:auto;width:50px'>x</div>"
                "<div id=c style='margin:auto;max-width:60px'>aaaa bbbb</div></div>",
                {{"a", 85, 0, 30, 20}, {"b", 150, 20, 50, 20}, {"c", 70, 100, 60, 40}});
    check_boxes("wrap-reverse", "<div style='display:flex;flex-wrap:wrap-reverse;width:200px;height:100px'>"
                "<div id=a style='margin-top:auto;width:50px;height:20px'></div>"
                "<div id=b style='margin-bottom:auto;width:50px;height:20px'></div></div>",
                {{"a", 0, 80, 50, 20}, {"b", 50, 0, 50, 20}});
    check_boxes("grid cells", "<div style='display:grid;width:200px;grid-template-columns:100px 100px;"
                "grid-template-rows:60px 60px;align-items:end'><div id=a style='margin-left:auto'>x</div>"
                "<div id=b style='margin-bottom:auto'>x</div><div id=c style='margin:0 auto;width:150px'>x</div>"
                "<div id=d style='margin:auto;justify-self:end;width:10px;height:10px'></div></div>",
                {{"a", 90, 40, 10, 20}, {"b", 100, 0, 100, 20}, {"c", 0, 100, 150, 20}, {"d", 145, 85, 10, 10}});
    check_boxes("auto columns", "<div style='display:grid;width:300px;grid-template-columns:auto 1fr'>"
                "<div id=a style='margin:0 auto;width:50px'>x</div><div id=b>b</div></div>",
                {{"a", 0, 0, 50, 20}, {"b", 50, 0, 250, 20}});
}

// An item of a column that is not stretched fits its content, within its own
// bounds and beside its own margins, and never breaks a word.
void test_column_items_that_fit_their_content() {
    check_boxes("bounds", "<div style='display:flex;flex-direction:column;width:200px;align-items:center'>"
                "<div id=a style='margin:0 20px'>aaaa bbbb cccc dddd eeee</div><div id=b style='max-width:60px'>"
                "aaaa bbbb</div><div id=c style='min-width:50px'>x</div><div id=d style='min-width:50%'>x</div></div>",
                {{"a", 20, 0, 160, 40}, {"b", 70, 40, 60, 40}, {"c", 75, 80, 50, 20}, {"d", 50, 100, 100, 20}});
    check_boxes("long words", "<div style='display:flex;flex-direction:column;width:100px;align-items:flex-start'>"
                "<div id=a>aaaaaaaaaaaaa</div><div id=b style='margin:0 60px'>aaaaaaaa bbb</div></div>",
                {{"a", 0, 0, 130, 20}, {"b", 60, 20, 80, 40}});
}

// A flex item is laid out twice. Its vertical text has to stand the same way
// both times.
void test_vertical_text_keeps_its_baselines() {
    check_boxes("inline flex box", "<div style='display:flex'><div id=a><div id=b style='writing-mode:vertical-rl'>"
                "<div id=c style='display:inline-flex;width:40px;align-items:flex-start'><i style='width:10px;height:5px'></i>"
                "</div></div></div></div>", {{"a", 0, 0, 44, 5}, {"b", 0, 0, 44, 5}, {"c", 0, 0, 40, 5}});
}

// The automatic minimum of a flex item: its contents, capped by a size and a
// maximum of its own.
void test_automatic_minimum_of_flex_items() {
    check_boxes("max-width", "<div style='display:flex;width:400px'><div id=a style='flex:1;max-width:100px;"
                "white-space:nowrap'>aaaa bbbb cccc dddd</div><div id=b style='flex:1'>x</div></div>",
                {{"a", 0, 0, 100, 20}, {"b", 100, 0, 300, 20}});
    const std::string column = "<div style='display:flex;flex-direction:column;height:100px;width:200px'>";
    check_boxes("set heights", column + "<div id=a style='height:80px'><i style='height:70px'></i></div>"
                "<div id=b style='height:80px'><i style='height:70px'></i></div></div>",
                {{"a", 0, 0, 200, 70}, {"b", 0, 70, 200, 70}});
    check_boxes("contents taller than the height", column + "<div id=a style='height:60px'><i style='height:90px'></i>"
                "</div><div id=b style='height:60px;overflow:hidden'><i style='height:90px'></i></div>"
                "<div id=c style='height:60px;min-height:0'><i style='height:90px'></i></div></div>",
                {{"a", 0, 0, 200, 60}, {"b", 0, 60, 200, 20}, {"c", 0, 80, 200, 20}});
    // A percentage of the height that is being decided is no content.
    check_boxes("percentage inside", column + "<div id=a style='height:80px'><div id=b style='height:50%'></div></div>"
                "<div id=c style='height:80px;display:flex;flex-direction:column'><i style='height:60px;flex:none'></i>"
                "<div style='flex:1'></div></div></div>", {{"a", 0, 0, 200, 40}, {"b", 0, 0, 200, 20}, {"c", 0, 40, 200, 60}});
    check_boxes("kept height", "<div style='display:flex;flex-direction:column;max-height:100px;width:200px'>"
                "<div id=a style='height:60px'><div id=b style='height:50%'></div><i style='height:70px'></i></div>"
                "<div id=c style='height:80px'></div></div>", {{"a", 0, 0, 200, 60}, {"b", 0, 0, 200, 30}, {"c", 0, 60, 200, 40}});
    check_boxes("a basis below the height", column + "<div id=a style='flex:0 0 0px;height:50px'><i style='height:30px'></i>"
                "</div></div>", {{"a", 0, 0, 200, 30}});
}

// `width: max-content` is what an item asks for, also after its line shrank it.
void test_keyword_widths_of_flex_items() {
    const std::string item = "<div style='display:flex'><div id=b style='width:";
    const std::string text = "'>aaaa aaaa aaaa</div></div></div></div>";
    for (const char* outer : {"display:grid", "display:flex", "display:flow-root"}) {
        const std::string box = std::string("<div style='width:60px;") + outer + "'><div id=a" +
                                (std::string_view(outer) == "display:flow-root" ? " style='float:left'>" : ">");
        check_boxes(outer, box + item + "max-content" + text, {{"a", 0, 0, 140, 20}, {"b", 0, 0, 140, 20}});
        check_boxes(outer, box + item + "fit-content" + text, {{"a", 0, 0, 60, 60}, {"b", 0, 0, 60, 60}});
    }
    check_boxes("min-content", "<div style='width:300px;display:flex'><div id=a>" + item + "min-content" + text,
                {{"a", 0, 0, 40, 60}, {"b", 0, 0, 40, 60}});
}

// A column item that is not stretched is as tall as its contents are at the
// width it gets, not at the width of the column.
void test_height_of_fitted_column_items() {
    const std::string column = "<div style='display:flex;flex-direction:column;width:200px;";
    check_boxes("percentage column", column + "align-items:center'><div id=a><div id=b style='width:50%'>aaaa aaaa</div>"
                "</div><div id=c style='align-self:stretch'>x</div></div>",
                {{"a", 55, 0, 90, 40}, {"b", 55, 0, 45, 40}, {"c", 0, 40, 200, 20}});
    check_boxes("aspect ratio", column + "align-items:flex-start'><div id=a style='aspect-ratio:1'>"
                "<i style='width:30px;height:10px'></i></div></div>", {{"a", 0, 0, 30, 30}});
    check_boxes("flexed", column + "align-items:flex-end;height:100px'><div id=a style='flex:1'><div id=b style='width:50%'>"
                "aaaa aaaa</div></div><div id=c style='height:20px'></div></div>",
                {{"a", 110, 0, 90, 80}, {"b", 110, 0, 45, 40}, {"c", 200, 80, 0, 20}});
}

// A relative box moves by percentages of its containing block's content box, and
// not at all by a percentage of a height that its contents decide.
void test_relative_percentage_offsets() {
    const std::string box = "<div id=a style='position:relative;top:50%;left:50%;width:20px;height:10px'></div>";
    check_boxes("fixed height", "<div style='width:400px;height:100px;padding:10px;border:5px solid'>" + box + "</div>",
                {{"a", 215, 65, 20, 10}});
    check_boxes("auto height", "<div style='width:400px'>" + box + "</div>", {{"a", 200, 0, 20, 10}});
    check_boxes("auto top", "<div style='width:400px'><div id=a style='position:relative;top:50%;bottom:4px;height:10px'>"
                "</div></div>", {{"a", 0, -4, 400, 10}});
    check_boxes("bottom and right", "<div style='width:400px;height:100px'><div id=a style='position:relative;"
                "bottom:20%;right:10%;height:10px'></div></div>", {{"a", -40, -20, 400, 10}});
    // Stretched to a height it had already.
    check_boxes("flex item", "<div style='display:flex;width:400px'><div style='flex:1'>" + box + "</div></div>",
                {{"a", 200, 5, 20, 10}});
    check_boxes("column item", "<div style='display:flex;flex-direction:column;width:400px;height:80px'>"
                "<div style='flex:1'>" + box + "</div></div>", {{"a", 200, 40, 20, 10}});
    check_boxes("between insets", "<div style='position:relative;width:400px;height:100px'>"
                "<div style='position:absolute;inset:10px'>" + box + "</div></div>", {{"a", 200, 50, 20, 10}});
    check_boxes("top alone between insets", "<div style='position:relative;width:400px;height:100px'>"
                "<div style='position:absolute;inset:10px'><div id=a style='position:relative;top:50%;height:10px'></div>"
                "<div id=b style='position:relative;bottom:25%;height:10px'></div></div></div>",
                {{"a", 10, 50, 380, 10}, {"b", 10, 0, 380, 10}});
    check_boxes("grid area", "<div style='display:grid;width:200px;grid-template-columns:40px 160px;grid-template-rows:30px 60px'>"
                "<i></i>" + box + "<i></i><div id=b style='position:relative;top:50%'></div></div>",
                {{"a", 120, 15, 20, 10}, {"b", 40, 60, 160, 60}});
    check_boxes("in text", "<div style='width:400px;height:100px'>aa <span id=a style='position:relative;top:50%'>bb</span></div>"
                "<div style='width:400px'>aa <span id=b style='position:relative;top:50%'>bb</span></div>",
                {{"a", 30, 48, 20, 24}, {"b", 30, 98, 20, 24}});
}

// css-sizing-4 §4.2: contents taller than the ratio allows stretch the box.
void test_automatic_minimum_of_a_ratio() {
    const auto box = [](const std::string& style, int content) {
        return "<div id=a style='width:100px;aspect-ratio:2;" + style + "'><div style='height:" + std::to_string(content) +
               "px'></div></div>";
    };
    check_boxes("shorter contents", box("", 20), {{"a", 0, 0, 100, 50}});
    check_boxes("taller contents", box("", 80), {{"a", 0, 0, 100, 80}});
    check_boxes("taller with a frame", box("padding:10px;box-sizing:border-box", 60), {{"a", 0, 0, 100, 80}});
    check_boxes("no more than the maximum", box("max-height:70px", 80), {{"a", 0, 0, 100, 70}});
    check_boxes("a minimum of its own", box("min-height:0", 80), {{"a", 0, 0, 100, 50}});
    check_boxes("a scroller", box("overflow:auto", 80), {{"a", 0, 0, 100, 50}});
    check_boxes("cut but no scroller", box("overflow:clip", 80), {{"a", 0, 0, 100, 80}});
    check_boxes("a row", box("display:flex", 80), {{"a", 0, 0, 100, 80}});
    check_boxes("a column", box("display:flex;flex-direction:column", 80), {{"a", 0, 0, 100, 80}});
    check_boxes("a column's contents", "<div id=a style='width:100px;aspect-ratio:2;display:flex;flex-direction:column'>"
                "<div id=b><p style='margin:0;height:70px'></p></div></div>", {{"a", 0, 0, 100, 70}, {"b", 0, 0, 100, 70}});
    check_boxes("lines", "<div id=a style='width:100px;aspect-ratio:2;display:flex;flex-wrap:wrap'><i style='width:60px;height:40px'></i>"
                "<i id=b style='width:60px;height:40px'></i></div>", {{"a", 0, 0, 100, 80}, {"b", 0, 40, 60, 40}});
    check_boxes("a row it stretches", "<div id=a style='width:100px;aspect-ratio:2;display:flex'><div id=b><p style='margin:0;height:80px'>"
                "</p></div></div>", {{"a", 0, 0, 100, 50}, {"b", 0, 0, 0, 50}});
    check_boxes("a centred row", "<div id=a style='width:100px;aspect-ratio:2;display:flex;align-items:center'>"
                "<div id=b style='width:9px;height:80px'></div></div>", {{"a", 0, 0, 100, 80}, {"b", 0, 0, 9, 80}});
    check_boxes("a grid", box("display:grid", 80), {{"a", 0, 0, 100, 80}});
    check_boxes("a height of its own", box("height:30px", 80), {{"a", 0, 0, 100, 30}});
}

// A form control or an image is one piece in its line, also as `inline`.
void test_inline_controls_keep_their_size() {
    for (const char* tag : {"<button id=a>x</button>", "<input id=a>", "<textarea id=a></textarea>", "<select id=a></select>"})
        check_boxes(tag, std::string("<style>#a{display:inline;vertical-align:top;box-sizing:border-box;margin:0;width:50px;height:30px}"
                                     "</style><div>") + tag + "</div>", {{"a", 0, 0, 50, 30}});
}

// CSS Flexbox §9.2: stretched over a known height, an item with a ratio is as
// wide as that makes it, and its width shrinks no further. As Chrome has it.
void test_ratio_of_stretched_flex_items() {
    const auto row = [](const std::string& container, const std::string& item, const std::string& content = "") {
        return "<div style='display:flex;width:300px;height:60px;" + container + "'><div id=a style='aspect-ratio:2;" + item +
               "'>" + content + "</div></div>";
    };
    const std::string frame = "padding:5px 10px;border:1px solid;margin:2px;";
    check_boxes("plain", row("", ""), {{"a", 0, 0, 120, 60}});
    check_boxes("with a frame", row("", frame), {{"a", 2, 2, 110, 56}});
    check_boxes("border box", row("", frame + "box-sizing:border-box"), {{"a", 2, 2, 112, 56}});
    check_boxes("maximum height", row("", "max-height:20px"), {{"a", 0, 0, 40, 20}});
    check_boxes("maximum width", row("", "max-width:20px"), {{"a", 0, 0, 20, 60}});
    check_boxes("no room", row("width:50px", ""), {{"a", 0, 0, 120, 60}});
    check_boxes("no room for contents", row("width:50px", "", "<p style='width:80px;height:5px;margin:0'></p>"), {{"a", 0, 0, 120, 60}});
    check_boxes("centred", row("align-items:center", ""), {{"a", 0, 30, 0, 0}});
    check_boxes("grows", row("", "flex:1"), {{"a", 0, 0, 300, 60}});
    check_boxes("auto margins", row("", "margin:auto 0"), {{"a", 0, 30, 0, 0}});
    check_boxes("own height", row("", "height:10px"), {{"a", 0, 0, 20, 10}});
    check_boxes("nested", row("", "flex:none;display:flex", "<i style='width:10px'></i>"), {{"a", 0, 0, 120, 60}});
}

// repeat(auto-fill) and repeat(auto-fit) fill what the other tracks leave.
void test_auto_repeat_beside_other_tracks() {
    check_boxes("columns", "<div style='display:grid;width:500px;gap:10px;grid-template-columns:100px repeat(auto-fill,90px) 50px'>"
                "<i></i><i></i><i></i><i id=a></i><i id=b></i><i id=c style='height:5px'></i></div>",
                {{"a", 310, 0, 90, 0}, {"b", 410, 0, 50, 0}, {"c", 0, 10, 100, 5}});
    check_boxes("rows", "<div style='display:grid;width:300px;height:200px;row-gap:5px;grid-auto-flow:column;"
                "grid-template-rows:repeat(2,20px) repeat(auto-fit,30px) 20px'>"
                "<i></i><i></i><i></i><i></i><i id=a></i><i id=b></i><i id=c></i></div>",
                {{"a", 0, 120, 150, 30}, {"b", 0, 155, 150, 20}, {"c", 150, 0, 150, 20}});
    check_boxes("no room", "<div style='display:grid;width:100px;grid-template-columns:90px repeat(auto-fill,50px)'>"
                "<i></i><i id=a></i><i id=b style='height:5px'></i></div>", {{"a", 90, 0, 50, 0}, {"b", 0, 0, 90, 5}});
}

// A percentage row gap is taken of the grid's height. In an auto height it
// adds nothing to that height, so the rows run over.
void test_percentage_row_gap() {
    const std::string items = "<i id=a style='height:20px'></i><i id=b style='height:30px'></i>";
    check_boxes("fixed", "<div style='display:grid;width:500px;height:100px;align-content:start;row-gap:10%'>" + items + "</div>",
                {{"a", 0, 0, 500, 20}, {"b", 0, 30, 500, 30}});
    check_boxes("auto", "<div id=g style='display:grid;width:500px;row-gap:10%'>" + items + "</div>",
                {{"g", 0, 0, 500, 50}, {"b", 0, 25, 500, 30}});
    check_boxes("calc", "<div id=g style='display:grid;width:500px;row-gap:calc(10% + 5px)'>" + items + "</div>",
                {{"g", 0, 0, 500, 55}, {"b", 0, 30.5, 500, 30}});
    check_boxes("min-height", "<div id=g style='display:grid;width:500px;min-height:100px;row-gap:20%'>" + items + "</div>",
                {{"g", 0, 0, 500, 100}, {"b", 0, 55, 500, 30}});
    check_boxes("stretched", "<div style='display:flex;width:500px;height:100px'>"
                "<div id=g style='display:grid;flex:1;align-content:start;row-gap:20%'>" + items + "</div></div>",
                {{"g", 0, 0, 500, 100}, {"b", 0, 40, 500, 30}});
}

// Percentages of a width that comes from the contents add nothing to it. They
// are then taken of what it became, so the contents run over.
void test_percentages_in_fitted_boxes() {
    const std::string pad = "<div id=a style='padding:0 10%'><i id=b style='width:50px;height:10px'></i></div>";
    check_boxes("float", "<div id=p style='float:left'>" + pad + "</div>",
                {{"p", 0, 0, 50, 10}, {"a", 0, 0, 50, 10}, {"b", 5, 0, 50, 10}});
    check_boxes("absolute box", "<div id=p style='position:absolute;left:20px;top:0'>" + pad + "</div>",
                {{"p", 20, 0, 50, 10}, {"b", 25, 0, 50, 10}});
    check_boxes("flex item", "<div style='display:flex;width:400px'><div id=p>" + pad + "</div><i id=c style='width:9px'></i></div>",
                {{"p", 0, 0, 50, 10}, {"b", 5, 0, 50, 10}, {"c", 50, 0, 9, 10}});
    // The item's own padding is a part of the row's width, which is known.
    check_boxes("on the item", "<div style='display:flex;width:400px'>" + pad + "</div>", {{"a", 0, 0, 130, 10}, {"b", 40, 0, 50, 10}});
    check_boxes("margins", "<div id=p style='float:left'><div id=a style='margin:0 10%'><i style='width:50px;height:10px'></i></div></div>",
                {{"p", 0, 0, 50, 10}, {"a", 5, 0, 40, 10}});
    check_boxes("widths", "<div id=p style='float:left'><div id=a style='padding:0 10%;width:50px;height:10px'></div>"
                "<div id=b style='padding:0 10%;width:50px;height:10px;box-sizing:border-box'></div></div>",
                {{"p", 0, 0, 50, 20}, {"a", 0, 0, 60, 10}, {"b", 0, 10, 50, 10}});
    check_boxes("calc", "<div id=p style='float:left'><div id=a style='padding:0 calc(10% + 5px)'><i id=b style='width:50px;height:10px'>"
                "</i></div></div>", {{"p", 0, 0, 60, 10}, {"b", 11, 0, 50, 10}});
    check_boxes("grid columns", "<div style='display:grid;width:400px;grid-template-columns:auto auto;justify-content:start'>" +
                pad + "<i id=c style='width:30px'></i></div>", {{"a", 0, 0, 50, 10}, {"b", 5, 0, 50, 10}, {"c", 50, 0, 30, 10}});
    check_boxes("grid area", "<div style='display:grid;width:400px;grid-template-columns:auto 100px'>" + pad + "</div>",
                {{"a", 0, 0, 300, 10}, {"b", 30, 0, 50, 10}});
    check_boxes("maximum", "<div style='display:grid;width:400px;grid-template-columns:auto auto;justify-content:start'>"
                "<div id=a style='max-width:20%'><i style='width:150px;height:10px'></i></div><i id=b style='width:30px'></i></div>",
                {{"a", 0, 0, 30, 10}, {"b", 150, 0, 30, 10}});
    check_boxes("gap", "<div id=p style='float:left'><div style='display:grid;grid-template-columns:20px 20px;column-gap:10%'>"
                "<i style='height:5px'></i><i id=a></i></div></div>", {{"p", 0, 0, 40, 5}, {"a", 24, 0, 20, 5}});
}

// An inline box has a fragment on every line that a box inside it reaches.
void test_nested_inline_boxes_over_lines() {
    check_boxes("three lines", "<div style='width:60px'>aa <a id=a>bbbb <b id=b>cccc dddd eeee</b></a> <b id=c>f</b></div>",
                {{"a", 0, 18, 40, 84}, {"b", 0, 38, 40, 64}, {"c", 50, 78, 10, 24}});
}

// Text cut short by an ellipsis or a line clamp still asks for all its width.
void test_cut_text_keeps_its_width() {
    const std::string cut = " style='min-width:0;overflow:hidden;white-space:nowrap;text-overflow:ellipsis'>";
    check_boxes("shared by two", "<div style='display:flex;width:300px'><div id=a" + cut + std::string(20, 'a') +
                "</div><div id=b" + cut + std::string(40, 'b') + "</div></div>",
                {{"a", 0, 0, 100, 20}, {"b", 100, 0, 200, 20}});
    check_boxes("shared by a nested one", "<div style='display:flex;width:300px'><div id=a style='min-width:0'><div" +
                cut + "aaaa<img style='width:160px;height:5px'></div></div><div id=b" + cut + std::string(40, 'b') +
                "</div></div>", {{"a", 0, 0, 100, 20}, {"b", 100, 0, 200, 20}});
    check_boxes("clamped", "<div style='display:grid;width:300px;grid-template-columns:auto auto'><div id=a><div"
                " style='display:-webkit-box;-webkit-box-orient:vertical;-webkit-line-clamp:1;overflow:hidden'>"
                "aaaaaaaaaa aaaaaaaaaa aaaaaaaaaa</div></div><div id=b>aaaaa aaaaa aaaaa aaaaa aaaaa</div></div>",
                {{"a", 0, 0, 175, 60}, {"b", 175, 0, 125, 60}});
}

// A collapsible space after another goes, whatever box edges lie between.
void test_spaces_collapse_across_inline_boxes() {
    check_boxes("edges", "<div style='width:200px'>aaa <b id=a> bbb</b> <b> </b> <b id=c>c</b></div>",
                {{"a", 40, -2, 30, 24}, {"c", 80, -2, 10, 24}});
    check_boxes("preserved", "<div style='width:200px'>aaa <b style='white-space:pre'>  b </b> <b id=c>c</b></div>",
                {{"c", 90, -2, 10, 24}});
}
