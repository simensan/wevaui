// Damaged pages through the whole C ABI: load, update, input, edits, unload.
//
//   weva_fuzz <seed> [--pages=N | --seconds=S] [--slow=S] <folder | page.html>...
//
// Every page starts as one of the given ones (with the .css next to it) and is
// cut, scrambled and spliced with awkward HTML and CSS. A page is named by its
// number, printed before a crash can hide it when --verbose is given:
// `weva_fuzz <number> --pages=1 <the same files>` repeats it. Run it on a
// -DWEVA_SANITIZERS=ON build to see memory errors. Fails on an index outside
// its draw and on a page slower than --slow seconds (default 20).
#include "weva_c.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

std::mt19937 rng;
size_t pick(size_t n) { return n ? rng() % n : 0; }

std::string read(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

const char* const kBits[] = {
    "{", "}", "(", ")", ";", ":", ",", "\"", "'", "<", ">", "/>", "</div>", "<table>", "<tr>", "<td colspan=99999>",
    "<select>", "<option>", "<dialog open>", "<input type=range>", "<textarea>", "<img src=x>", "<svg><path d='M0 0",
    "<!--", "-->", "<style>", "</style>", "&#x110000;", "&amp",
    "calc(", "var(--a)", "var(--a,", "--a:var(--b);--b:var(--a);", "1e999px", "-1e38px", "nan", "0.0000001px", "100%",
    "999999999px", "9000", "display:grid;", "display:flex;", "display:inline-flex;", "display:table-cell;",
    "display:none;", "display:contents;", "float:left;", "position:absolute;", "position:fixed;",
    "position:sticky;top:0;", "columns:3;", "column-span:all;",
    "grid-template-columns:repeat(auto-fill,minmax(0,1fr));", "grid-template-columns:subgrid;",
    "grid-column:-9999/99999;", "grid-template-columns:repeat(9999,1px);", "writing-mode:vertical-rl;",
    "overflow:auto;", "overflow:hidden;border-radius:50%;", "transform:rotate(45deg) scale(0);", "filter:blur(9px);",
    "backdrop-filter:blur(3px);", "opacity:.5;", "mix-blend-mode:multiply;",
    "clip-path:polygon(0 0,100% 0,50% 100%);", "mask:linear-gradient(#000,transparent);",
    "background:conic-gradient(red,blue);", "background:radial-gradient(circle at 0 0,red 0,blue 0);",
    "border-image:linear-gradient(red,blue) 9 / 9px / 9px space;", "border:99px double red;",
    "box-shadow:0 0 99px 9px red,inset 0 0 9px blue;", "text-shadow:0 0 9px red;", "font-size:0;", "font-size:900px;",
    "line-height:0;", "letter-spacing:-9px;", "white-space:pre;", "word-break:break-all;", "overflow-wrap:anywhere;",
    "padding:99px;", "text-overflow:ellipsis;", "-webkit-line-clamp:2;", "text-decoration:underline wavy 9px;",
    "transition:all 1s;", "animation:a 1s infinite;", "@keyframes a{from{left:0}to{left:9px;transform:none}}",
    "@media (min-width:1px){", "@container (width>1px){", "container-type:inline-size;", "@layer a,b;",
    "@import url(x);", ":has(> .a)", ":nth-child(2n+1 of .a)", ":not(:is(.a,.b))",
    "::before{content:counter(a) \"x\";counter-increment:a}", "order:-1;", "aspect-ratio:1/0;", "width:min-content;",
    "width:fit-content;", "max-width:0;", "min-height:100%;", "inset:0;", "z-index:-2147483648;",
    "\xF0\x9F\x98\x80", "\xD8\xA7\xD9\x84", "\xE2\x80\x8F", "\xFF\xFE", "\xCC\x81\xCC\x81"};

const char* bit() { return kBits[pick(std::size(kBits))]; }

void damage(std::string& text, size_t times) {
    while (times--) {
        const size_t at = pick(text.size() + 1);
        switch (pick(6)) {
            case 0: text.erase(at, pick(40)); break;
            case 1: case 2: case 3: text.insert(at, bit()); break;
            case 4: {
                const std::string part = text.empty() ? "" : text.substr(pick(text.size()), pick(200));
                text.insert(at, part);
                break;
            }
            case 5: if (at < text.size()) text[at] = static_cast<char>(rng()); break;
        }
    }
}

// One damaged page and a few things a user or a script may do to it.
bool run(std::string html, std::string css) {
    if (html.size() > 20000) html.resize(20000);
    damage(html, 1 + pick(12));
    damage(css, 1 + pick(12));
    weva_config config{};
    config.viewport_width = 200 + static_cast<int>(pick(1200));
    config.viewport_height = 100 + static_cast<int>(pick(900));
    config.device_pixel_ratio = 1;
    config.use_user_agent_stylesheet = 1;
    const weva_document_t doc = weva_document_create(&config);
    weva_document_add_css(doc, css.data(), css.size());
    weva_document_load_html(doc, html.data(), html.size());
    weva_document_update(doc, 0);
    std::vector<weva_element_t> all(weva_document_query_all(doc, "*", nullptr, 0));
    weva_document_query_all(doc, "*", all.data(), all.size());
    for (int step = 0; step < 6 && !all.empty(); ++step) {
        const weva_element_t e = all[pick(all.size())];
        std::string text = bit();
        damage(text, 1);
        switch (pick(10)) {
            case 0: weva_element_set_attribute(doc, e, "style", text.c_str()); break;
            case 1: weva_element_set_attribute(doc, e, "class", pick(2) ? "a" : "b active selected"); break;
            case 2: weva_element_set_text(doc, e, text.c_str()); break;
            case 3: weva_element_set_html(doc, e, text.data(), text.size()); break;
            case 4: weva_document_set_pointer(doc, static_cast<double>(pick(800)), static_cast<double>(pick(600)), pick(2) != 0); break;
            case 5: weva_document_key(doc, static_cast<int32_t>(pick(12)), static_cast<uint32_t>(pick(4)), 1); break;
            case 6: weva_document_text_input(doc, text.c_str()); break;
            case 7: weva_document_set_viewport(doc, 1 + static_cast<int>(pick(1500)), 1 + static_cast<int>(pick(900))); break;
            case 8: weva_element_remove(doc, e); break;
            case 9: weva_element_set_scroll(doc, e, 0, static_cast<double>(pick(2000))); break;
        }
        weva_document_update(doc, static_cast<double>(pick(3)) * 0.1);
    }
    bool ok = true;
    size_t draws = 0;
    const weva_draw* draw = weva_document_draws(doc, &draws);
    for (size_t i = 0; i < draws; ++i)
        for (size_t k = 0; k < draw[i].index_count; ++k) ok &= draw[i].indices[k] < draw[i].vertex_count;
    weva_document_destroy(doc);
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    unsigned seed = 0;
    unsigned long limit = 0;
    double duration = 0, slow = 20;
    bool verbose = false, seeded = false;
    std::vector<std::filesystem::path> files;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.rfind("--pages=", 0) == 0) limit = std::strtoul(arg.c_str() + 8, nullptr, 10);
        else if (arg.rfind("--seconds=", 0) == 0) duration = std::atof(arg.c_str() + 10);
        else if (arg.rfind("--slow=", 0) == 0) slow = std::atof(arg.c_str() + 7);
        else if (arg == "--verbose") verbose = true;
        else if (!seeded) { seed = static_cast<unsigned>(std::strtoul(arg.c_str(), nullptr, 10)); seeded = true; }
        else if (std::filesystem::is_directory(arg)) {
            for (const auto& entry : std::filesystem::directory_iterator(arg))
                if (entry.path().extension() == ".html") files.push_back(entry.path());
        } else files.push_back(arg);
    }
    if (files.empty() || (!limit && duration <= 0)) {
        std::fprintf(stderr, "usage: weva_fuzz <seed> (--pages=N | --seconds=S) [--slow=S] [--verbose] <folder | page.html>...\n");
        return 2;
    }
    std::sort(files.begin(), files.end());
    std::vector<std::pair<std::string, std::string>> pages;
    for (std::filesystem::path file : files) {
        std::string html = read(file);
        pages.emplace_back(std::move(html), read(file.replace_extension(".css")));
    }

    using Clock = std::chrono::steady_clock;
    const auto since = [](Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); };
    const Clock::time_point start = Clock::now();
    unsigned long count = 0;
    double worst = 0;
    unsigned worst_page = 0;
    bool ok = true;
    for (; limit ? count < limit : since(start) < duration; ++count) {
        const unsigned page = seed + static_cast<unsigned>(count) * 1000;
        if (verbose) { std::printf("page %u\n", page); std::fflush(stdout); }
        rng.seed(page);
        const auto& source = pages[pick(pages.size())];
        const Clock::time_point began = Clock::now();
        if (!run(source.first, source.second)) {
            std::printf("page %u: an index is outside its draw\n", page);
            ok = false;
        }
        const double took = since(began);
        if (took > worst) { worst = took; worst_page = page; }
        if (took > slow) { std::printf("page %u took %.1f s\n", page, took); ok = false; }
    }
    std::printf("seed %u: %lu pages, slowest %.2f s (page %u)\n", seed, count, worst, worst_page);
    return ok ? 0 : 1;
}
