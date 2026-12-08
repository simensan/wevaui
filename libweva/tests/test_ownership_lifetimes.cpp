#include "check.h"
#include "weva/ref.h"
#include "weva_c.h"

#include <cstring>
#include <utility>

namespace {
struct Owner : weva::RefCounted {
    weva::Ref<Owner> child;
    int* destroyed;
    explicit Owner(int* count) : destroyed(count) {}
    ~Owner() override { ++*destroyed; }
};

void assignment(bool move) {
    int destroyed = 0;
    auto root = weva::make_ref<Owner>(&destroyed);
    root->child = weva::make_ref<Owner>(&destroyed);
    auto* child = root->child.get();
    if (move) root = std::move(root->child);
    else root = root->child;
    CHECK(destroyed == 1);
    CHECK(root.get() == child);
    CHECK(root && root->ref_count() == 1);
    root.reset();
    CHECK(destroyed == 2);
}

struct ResetProbe : weva::RefCounted {
    weva::Ref<ResetProbe>* owner;
    bool* saw_empty;
    ResetProbe(weva::Ref<ResetProbe>* ref, bool* result) : owner(ref), saw_empty(result) {}
    ~ResetProbe() override { *saw_empty = !*owner; }
};

void reset() {
    bool saw_empty = false;
    weva::Ref<ResetProbe> ref;
    ref = weva::make_ref<ResetProbe>(&ref, &saw_empty);
    ref.reset();
    CHECK(saw_empty);
    CHECK(!ref);
}

void ordinary_refs() {
    int destroyed = 0;
    auto first = weva::make_ref<Owner>(&destroyed);
    auto shared = first;
    CHECK(first->ref_count() == 2);
    auto* alias = &first;
    first = *alias;
    first = std::move(*alias);
    CHECK(first == shared && first->ref_count() == 2);
    auto other = weva::make_ref<Owner>(&destroyed);
    other = shared;
    CHECK(destroyed == 1 && other == shared && other->ref_count() == 3);
    shared = std::move(other);
    CHECK(!other && shared == first && first->ref_count() == 2);
    first.reset();
    shared.reset();
    CHECK(destroyed == 2);
}

void model_version() {
    CHECK(weva_document_model_structure_version(nullptr) == 0);
    auto doc = weva_document_create(nullptr);
    CHECK(doc != nullptr);
    const char* html = "<body><input id=a><div id=holder></div></body>";
    CHECK(weva_document_load_html(doc, html, std::strlen(html)) == WEVA_OK);
    const auto a = weva_document_query(doc, "#a");
    auto version = weva_document_model_structure_version(doc);
    const auto topology = weva_document_structure_version(doc);
    CHECK(weva_element_set_attribute(doc, a, "data-model", "Value") == WEVA_OK);
    CHECK(weva_document_structure_version(doc) == topology);
    CHECK(weva_document_model_structure_version(doc) != version);
    version = weva_document_model_structure_version(doc);
    CHECK(weva_element_set_attribute(doc, a, "class", "unrelated") == WEVA_OK);
    CHECK(weva_document_model_structure_version(doc) == version);
    CHECK(weva_element_set_attribute(doc, a, "data-model", "Next") == WEVA_OK);
    CHECK(weva_document_model_structure_version(doc) != version);
    version = weva_document_model_structure_version(doc);
    CHECK(weva_element_set_attribute(doc, a, "data-model", nullptr) == WEVA_OK);
    CHECK(weva_document_model_structure_version(doc) != version);
    version = weva_document_model_structure_version(doc);
    const char* fragment = "<input data-model=Value>";
    CHECK(weva_element_set_html(doc, weva_document_query(doc, "#holder"), fragment, std::strlen(fragment)) == WEVA_OK);
    CHECK(weva_document_model_structure_version(doc) != version);
    weva_document_destroy(doc);
}

void grid_document(const char* css, bool verify) {
    weva_config cfg{};
    cfg.viewport_width = 600;
    cfg.viewport_height = 200;
    cfg.use_user_agent_stylesheet = 1;
    auto doc = weva_document_create(&cfg);
    CHECK(doc != nullptr);
    const char* html = "<body><div id=p><div id=c><div id=a></div><div id=b></div></div></div></body>";
    CHECK(weva_document_load_html(doc, html, std::strlen(html)) == WEVA_OK);
    CHECK(weva_document_set_css(doc, css, std::strlen(css)) == WEVA_OK);
    CHECK(weva_document_update(doc, 0) == WEVA_OK);
    if (verify) {
        double x = 0, y = 0, width = 0, height = 0;
        const auto a = weva_document_query(doc, "#a");
        CHECK(weva_element_bounds(doc, a, &x, &y, &width, &height) == WEVA_OK);
        CHECK(width == 300);
        const auto b = weva_document_query(doc, "#b");
        CHECK(weva_element_bounds(doc, b, &x, &y, &width, &height) == WEVA_OK);
        CHECK(width == 300 && y == 10);
    }
    weva_document_destroy(doc);
}

void grid() {
    const char* standalone = "body{margin:0}#p{display:block}#c{display:grid;width:300px;grid-template-columns:subgrid}#a,#b{height:10px}";
    grid_document(standalone, true);
    // The subgrid property has no effect on a block item. Its unconsumed
    // parent-track handoff must not survive into another document's BoxIds.
    grid_document("body{margin:0}#p{display:grid;width:300px;grid-template-columns:100px 200px}#c{display:block;grid-column:span 2;grid-template-columns:subgrid}#a,#b{height:10px}", false);
    grid_document(standalone, true);
}
} // namespace

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "all";
    if (!std::strcmp(mode, "all") || !std::strcmp(mode, "copy")) assignment(false);
    if (!std::strcmp(mode, "all") || !std::strcmp(mode, "move")) assignment(true);
    if (!std::strcmp(mode, "all") || !std::strcmp(mode, "reset")) reset();
    if (!std::strcmp(mode, "all") || !std::strcmp(mode, "refs")) ordinary_refs();
    if (!std::strcmp(mode, "all") || !std::strcmp(mode, "grid")) grid();
    if (!std::strcmp(mode, "all") || !std::strcmp(mode, "model")) model_version();
    std::printf("ownership lifetimes: %d checks, %d failures\n", wevatest::checks, wevatest::failures);
    return wevatest::failures ? 1 : 0;
}
