#include "weva/hit_test.h"

#include "weva/computed_style.h"
#include "weva/dom.h"
#include "weva/form_state.h"
#include "weva/positioning.h"
#include "weva/paint.h"
#include "weva/tessellate.h"
#include <cmath>
#include <algorithm>
#include <memory>

namespace weva {

namespace {

std::string_view get(const ComputedStyle* s, PropertyName property) {
    return s ? s->get(property) : std::string_view();
}

// CSS UI L4 §6: `pointer-events: none` makes the box and its descendants
// invisible to hit testing. A descendant may take it back, so this is asked
// per box on the way down rather than pruning the subtree.
bool ignores_pointer(const ComputedStyle* style) {
    return get(style, WEVA_PROP("pointer-events")) == "none";
}

// CSS 2.1 §11.2: a hidden box is not a hit target. It still lays out, and its
// children may set `visible` again, so this too is per box.
bool is_invisible(const ComputedStyle* style) { return get(style, WEVA_PROP("visibility")) == "hidden"; }

bool local_transform(const BoxTree& tree, BoxId id, const LayoutContext& ctx, Transform2D* out) {
    const Box& b = tree[id];
    if (!b.style || b.width <= 0 || b.height <= 0 || b.kind == BoxKind::Text ||
        b.kind == BoxKind::Line || b.kind == BoxKind::AnonymousBlock ||
        b.kind == BoxKind::AnonymousInline) return false;
    if (!has_transform_property(b.style)) return false;
    const auto* parent = b.parent == kNoBox ? nullptr : tree[b.parent].style;
    return resolve_transform(b.style, ctx, font_size_px(b.style, parent, ctx), b.width, b.height, out);
}

bool unapply(const Transform2D& t, double* x, double* y) {
    const double determinant = double(t.a) * t.d - double(t.b) * t.c;
    if (determinant == 0 || !std::isfinite(determinant)) return false;
    const double dx = *x - t.tx, dy = *y - t.ty;
    *x = (t.d * dx - t.c * dy) / determinant;
    *y = (t.a * dy - t.b * dx) / determinant;
    return std::isfinite(*x) && std::isfinite(*y);
}

bool rounded_box_contains(const BoxTree& tree, BoxId id, const LayoutContext& ctx,
                          double bx, double by, double x, double y, bool padding) {
    const Box& b = tree[id];
    double left = bx, top = by, width = b.width, height = b.height;
    if (padding) {
        left += b.border_left; top += b.border_top;
        width -= b.border_left + b.border_right; height -= b.border_top + b.border_bottom;
    }
    // Most rejected clips are outside the rectangle altogether. Resolve
    // CSS radii only when the point can reach one of its rounded corners.
    if (x < left || x >= left + width || y < top || y >= top + height) return false;
    BorderRadii radii;
    if (b.style && b.kind == BoxKind::Block) {
        const auto* parent = b.parent == kNoBox ? nullptr : tree[b.parent].style;
        radii = clamp_radii_to_rect(resolve_border_radii(b.style, b.width, b.height, ctx,
                                   font_size_px(b.style, parent, ctx)), b.width, b.height);
    }
    if (padding)
        radii = inset_radii(radii, b.border_top, b.border_right, b.border_bottom, b.border_left);
    const auto corner = [&](const CornerRadius& radius, double cx, double cy, bool in_corner) {
        if (!in_corner || radius.x_radius <= 0 || radius.y_radius <= 0) return true;
        const double dx = (x - cx) / radius.x_radius, dy = (y - cy) / radius.y_radius;
        return dx * dx + dy * dy <= 1;
    };
    const auto& tl = radii.top_left; const auto& tr = radii.top_right;
    const auto& bl = radii.bottom_left; const auto& br = radii.bottom_right;
    return corner(tl, left + tl.x_radius, top + tl.y_radius, x < left + tl.x_radius && y < top + tl.y_radius) &&
           corner(tr, left + width - tr.x_radius, top + tr.y_radius, x > left + width - tr.x_radius && y < top + tr.y_radius) &&
           corner(bl, left + bl.x_radius, top + height - bl.y_radius, x < left + bl.x_radius && y > top + height - bl.y_radius) &&
           corner(br, left + width - br.x_radius, top + height - br.y_radius, x > left + width - br.x_radius && y > top + height - br.y_radius);
}

bool outside_clip_path(const BoxTree& tree, BoxId id, const LayoutContext& ctx, double bx, double by,
                       double x, double y) {
    const Box& b = tree[id];
    if (!b.style || b.kind == BoxKind::Text || b.kind == BoxKind::Line ||
        b.kind == BoxKind::AnonymousBlock || b.kind == BoxKind::AnonymousInline) return false;
    const std::string_view raw = get(b.style, WEVA_PROP("clip-path"));
    if (raw.empty() || raw == "none") return false;
    const auto* parent = b.parent == kNoBox ? nullptr : tree[b.parent].style;
    std::vector<ClipPoint> shape;
    if (!resolve_clip_path(b.style, ctx, font_size_px(b.style, parent, ctx), Rect(bx, by, b.width, b.height), &shape))
        return false;
    // The winding number: how often the outline goes round the point.
    int winding = 0;
    for (size_t i = 0; i < shape.size(); ++i) {
        const ClipPoint& p = shape[i];
        const ClipPoint& q = shape[(i + 1) % shape.size()];
        if ((p.y <= y) == (q.y <= y)) continue;
        const double side = (q.x - p.x) * (y - p.y) - (x - p.x) * (q.y - p.y);
        if (q.y > p.y ? side > 0 : side < 0) winding += q.y > p.y ? 1 : -1;
    }
    return winding == 0;
}

struct Search {
    const BoxTree& tree;
    const LayoutContext& ctx;
    HitTestOptions options;

    struct Overflow {
        BoxId owner;
        bool outside, any_outside;
        double scroll_x, scroll_y;
        std::shared_ptr<const Overflow> parent;
    };

    std::shared_ptr<const Overflow> applicable(const std::shared_ptr<const Overflow>& node,
            BoxId cb, double* ox, double* oy) const {
        if (!node) return {};
        auto parent = applicable(node->parent, cb, ox, oy);
        if (!overflow_clip_applies(tree, node->owner, cb)) {
            *ox += node->scroll_x; *oy += node->scroll_y;
            return parent;
        }
        if (parent == node->parent) return node;
        auto copy = std::make_shared<Overflow>(*node);
        copy->parent = std::move(parent);
        copy->any_outside = copy->outside || (copy->parent && copy->parent->any_outside);
        return copy;
    }

    struct Layer : LayerPlace {
        BoxId id = kNoBox;
        double ox = 0, oy = 0;
        bool blocked = false;
        double x = 0, y = 0;
        std::shared_ptr<const Overflow> overflow;
    };

    // Nothing in a subtree is anywhere near the point. A sticky box and one
    // that leaves a scroller are not where layout put them.
    bool misses(BoxId id, double ox, double oy, double x, double y) const {
        const Box& b = tree[id];
        const double lx = x - ox - b.x, ly = y - oy - b.y;
        return b.subtree_known && !b.has_sticky && !options.exhaustive &&
               (lx < b.ink.x0 - 1 || lx > b.ink.x1 + 1 || ly < b.ink.y0 - 1 || ly > b.ink.y1 + 1) &&
               !subtree_has_overflow_escape(tree, id);
    }

    // Walks a subtree back to front and returns the deepest, latest box that
    // contains the point. `ox`/`oy` is the box's own origin in document
    // coordinates.
    //
    // Backwards because paint goes forwards: the last box drawn is the one on
    // top, and the first hit found walking in reverse is that box. `apart` and
    // `layers` are those of paint_recursive.
    BoxId visit(BoxId id, double ox, double oy, bool blocked, double x, double y,
                std::shared_ptr<const Overflow> overflow = {}, bool apart = false,
                std::vector<Layer>* layers = nullptr) const {
        const Box& b = tree[id];
        // Nothing here can be hit. A box without a style does as its parent.
        if (!b.takes_pointer && (b.style || blocked) && !options.ignore_pointer_events && !options.exhaustive)
            return kNoBox;
        if (overflow && (b.position == PositionType::Absolute || b.position == PositionType::Fixed)) {
            const BoxId cb = (b.position == PositionType::Absolute
                ? resolve_absolute_containing_block(tree, id, ctx) : resolve_fixed_containing_block(tree, id, ctx)).box;
            overflow = applicable(overflow, cb, &ox, &oy);
        }
        const bool lifted_below = b.has_layers || b.negative_below;
        const double bx = ox + b.x + b.sticky_offset_x, by = oy + b.y + b.sticky_offset_y;
        Transform2D local;
        if (local_transform(tree, id, ctx, &local)) {
            x -= bx; y -= by;
            if (!unapply(local, &x, &y)) return kNoBox;
            x += bx; y += by;
        }
        // Nothing below the box gets out of its clip-path, wherever it is
        // positioned.
        if (outside_clip_path(tree, id, ctx, bx, by, x, y)) return kNoBox;
        const bool ignore = options.ignore_pointer_events ? false : (b.style ? ignores_pointer(b.style) : blocked);
        const bool clipped_self = overflow && overflow->any_outside;
        if (clipped_self && !subtree_has_overflow_escape(tree, id)) return kNoBox;
        bool visit_children = true;
        // Keep the clip's owner so a descendant positioned against an external
        // containing block can escape it. Ordinary offscreen branches still prune.
        if (clips_overflow(b)) {
            const bool outside = !rounded_box_contains(tree, id, ctx, bx, by, x, y, true);
            if (outside && !subtree_has_overflow_escape(tree, id)) visit_children = false;
            if (visit_children && (outside || b.scroll_x != 0 || b.scroll_y != 0))
                overflow = std::make_shared<Overflow>(Overflow{id, outside, outside || clipped_self,
                    b.scroll_x, b.scroll_y, overflow});
        }
        // Children sit on the parent's BORDER-BOX origin. Layout has already
        // baked the padding into each child's own x and y -- which is what
        // absolute_position assumes when it simply sums the chain, and what
        // paint assumes when it hands its own x and y down untouched.
        //
        // Adding the padding here as well double-counted it, so every child of
        // a padded box was tested at the wrong place. It went unnoticed because
        // the first tests used `margin: 0` markup with no padding anywhere; the
        // demo panel has `padding: 20px` and hit testing its button returned
        // the progress bar thirty pixels above it.
        //
        // A scroll container's children are drawn shifted by its offset, so
        // they are hit there too: the point is over what you can SEE at it.
        const double cx = bx - b.scroll_x, cy = by - b.scroll_y;
        // The REVERSE of paint order, not the reverse of tree order: what you
        // click is what is drawn on top, and the two are different whenever a
        // positioned element is declared before an in-flow sibling. Walking
        // the child list backwards meant a `position: fixed` popover drawn
        // over a later <div> was not clickable anywhere it overlapped it --
        // every click went to the div underneath.
        std::vector<Layer> own_layers;
        const bool sorts = !layers && !apart && lifted_below && visit_children &&
                           (b.layers_cross || tree.table_borders(id));
        if (layers || sorts) {
            std::vector<Layer>* into = layers ? layers : &own_layers;
            if (visit_children) for (const BoxId c : ChildPaintOrder(tree, id, ChildPaintOrder::Flow)) {
                if (misses(c, cx, cy, x, y)) continue;
                // A cell is hit where its content is painted, though its
                // background stays under the table's borders.
                const StackingLayer at = stacking_layer(tree, c);
                if (at.layer) into->push_back(Layer{{at, into->size()}, c, cx, cy, ignore, x, y, overflow});
                if (!at.isolates && (tree[c].has_layers || tree[c].negative_below))
                    visit(c, cx, cy, ignore, x, y, overflow, true, into);
            }
            if (layers) return kNoBox;
            std::sort(own_layers.begin(), own_layers.end());
        }
        const auto layer_hit = [&](bool behind) {
            for (auto l = own_layers.rbegin(); l != own_layers.rend(); ++l) {
                if ((l->at.z < 0) != behind) continue;
                const BoxId hit = visit(l->id, l->ox, l->oy, l->blocked, l->x, l->y, l->overflow, !l->at.isolates);
                if (hit != kNoBox) return hit;
            }
            return kNoBox;
        };
        if (const BoxId hit = layer_hit(false); hit != kNoBox) return hit;
        if (visit_children) {
            const bool flow = apart || sorts;
            const ChildPaintOrder order(tree, id, flow ? ChildPaintOrder::Flow : ChildPaintOrder::Layers);
            for (auto i = order.rbegin(); i != order.rend(); ++i) {
                if (misses(*i, cx, cy, x, y) || (flow && stacking_layer(tree, *i).layer)) continue;
                if (const BoxId hit = visit(*i, cx, cy, ignore, x, y, overflow, flow); hit != kNoBox) return hit;
            }
        }
        const auto self_hit = [&]() -> BoxId {
        // Internal table tracks contribute backgrounds, but cells (or the
        // table when no cell is above it) are the pointer targets. Events on
        // a cell still bubble through its row and row group in the DOM.
        switch (b.display) {
            case DisplayKind::TableRow: case DisplayKind::TableRowGroup:
            case DisplayKind::TableHeaderGroup: case DisplayKind::TableFooterGroup:
            case DisplayKind::TableColumn: case DisplayKind::TableColumnGroup:
                return kNoBox;
            default: break;
        }
        if (ignore || clipped_self) return kNoBox;
        if (!options.include_hidden && b.style && is_invisible(b.style)) return kNoBox;
        if (b.width <= 0 || b.height <= 0) return kNoBox;
        if (x < bx || x >= bx + b.width || y < by || y >= by + b.height) return kNoBox;
        if (!rounded_box_contains(tree, id, ctx, bx, by, x, y, false)) return kNoBox;
        // Anonymous text/line boxes belong to their nearest element. Use DOM
        // ancestry there: promoted popovers retain inertness, modals escape it.
        BoxId owner = id;
        while (owner != kNoBox && !tree[owner].element) owner = tree[owner].parent;
        if (owner != kNoBox && form_is_inert(*tree[owner].element)) return kNoBox;
        return id;
        };
        if (const BoxId hit = layer_hit(true); hit != kNoBox) return hit;
        return self_hit();
    }
};

}   // namespace

BoxId box_at_point(const BoxTree& tree, BoxId root, double x, double y, const LayoutContext* context,
                   HitTestOptions options) {
    if (root == kNoBox || root >= tree.size()) return kNoBox;
    const LayoutContext fallback;
    const Search search{tree, context ? *context : fallback, options};
    return search.visit(root, 0, 0, false, x, y);
}

BoxId box_at_point(const BoxTree& tree, BoxId root, double x, double y, const LayoutContext* context) {
    return box_at_point(tree, root, x, y, context, HitTestOptions{});
}

const Element* element_at_point(const BoxTree& tree, BoxId root, double x, double y, const LayoutContext* context,
                                HitTestOptions options) {
    BoxId hit = box_at_point(tree, root, x, y, context, options);
    while (hit != kNoBox && !tree[hit].element) hit = tree[hit].parent;
    return hit == kNoBox ? nullptr : tree[hit].element;
}

const Element* element_at_point(const BoxTree& tree, BoxId root, double x, double y, const LayoutContext* context) {
    BoxId hit = box_at_point(tree, root, x, y, context);
    // Anonymous boxes, line boxes and text runs are not elements. The element
    // hit is the nearest one that encloses them, which is why hovering a word
    // hovers the paragraph it is set in.
    while (hit != kNoBox && !tree[hit].element) hit = tree[hit].parent;
    return hit == kNoBox ? nullptr : tree[hit].element;
}

bool point_to_layout(const BoxTree& tree, BoxId box, const LayoutContext& context, double* x, double* y) {
    if (box == kNoBox || box >= tree.size() || !x || !y) return false;
    Transform2D combined;
    for (BoxId id = box; id != kNoBox; id = tree[id].parent) {
        Transform2D local;
        if (!local_transform(tree, id, context, &local)) continue;
        double ox = 0, oy = 0;
        visual_position(tree, id, &ox, &oy);
        combined = combined.multiply(Transform2D::translate(float(-ox), float(-oy))
            .multiply(local).multiply(Transform2D::translate(float(ox), float(oy))));
    }
    return unapply(combined, x, y);
}

}   // namespace weva
