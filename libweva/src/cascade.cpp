#include "weva/cascade.h"

#include "weva/css_value.h"
#include "weva/css_token.h"
#include "weva/at_import.h"
#include "weva/env_attr.h"
#include "weva/keyword_resolver.h"
#include "weva/shorthand.h"
#include "weva/logical.h"
#include "weva/dom.h"
#include "weva/form_state.h"
#include "weva/variable_resolver.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <iterator>

namespace weva {

namespace {
// `@font-face` descriptor values. A family is one quoted or unquoted name;
// `src` is an ordered list of url()/local() entries for the host to try.
std::string_view descriptor_trim(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\n')) value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\n')) value.remove_suffix(1);
    return value;
}

std::string_view unquote_family(std::string_view value) {
    value = descriptor_trim(value);
    if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front())
        value = descriptor_trim(value.substr(1, value.size() - 2));
    return value;
}

bool iequals_ascii(std::string_view a, std::string_view b);

// Every src entry in order: "url:<path>" or "local:<name>", unquoted.
std::vector<std::string> font_sources(std::string_view value) {
    std::vector<CssToken> tokens;
    CssParseError error;
    if (!CssTokenizer(value, false).tokenize(&tokens, &error)) return {};
    std::vector<std::string> out;
    size_t i = 0;
    const auto kind = [&] { return i < tokens.size() ? tokens[i].kind : CssTokenKind::Eof; };
    const auto whitespace = [&] { while (kind() == CssTokenKind::Whitespace) ++i; };
    whitespace();
    while (kind() != CssTokenKind::Eof) {
        std::string argument;
        bool url = kind() == CssTokenKind::Url;
        if (url) {
            argument = tokens[i++].text;
        } else if (kind() == CssTokenKind::Function &&
                   (iequals_ascii(tokens[i].text, "url") || iequals_ascii(tokens[i].text, "local"))) {
            url = iequals_ascii(tokens[i++].text, "url");
            whitespace();
            if (kind() == CssTokenKind::String) {
                // Tokenization already handles escaped quotes, commas and
                // closing parentheses inside strings.
                argument = tokens[i++].text;
                whitespace();
            } else if (!url) {
                while (kind() == CssTokenKind::Ident) {
                    if (!argument.empty()) argument += ' ';
                    argument += tokens[i++].text;
                    whitespace();
                }
            } else return {};
            if (kind() != CssTokenKind::RParen) return {};
            ++i;
        } else return {};
        if (url) argument = std::string(descriptor_trim(argument));
        if (!argument.empty()) out.push_back((url ? "url:" : "local:") + argument);
        whitespace();
        // Keep the existing format/technology-hint behavior: the host tries
        // the source bytes. Consume whole functions so their punctuation
        // cannot become another source entry.
        while (kind() == CssTokenKind::Function &&
               (iequals_ascii(tokens[i].text, "format") || iequals_ascii(tokens[i].text, "tech"))) {
            ++i;
            int depth = 1;
            while (depth > 0 && kind() != CssTokenKind::Eof) {
                if (kind() == CssTokenKind::Function || kind() == CssTokenKind::LParen) ++depth;
                else if (kind() == CssTokenKind::RParen) --depth;
                else if (kind() == CssTokenKind::BadString || kind() == CssTokenKind::BadUrl) return {};
                ++i;
            }
            if (depth != 0) return {};
            whitespace();
        }
        if (kind() == CssTokenKind::Eof) break;
        if (kind() != CssTokenKind::Comma) return {};
        ++i;
        whitespace();
        if (kind() == CssTokenKind::Eof) return {};
    }
    return out;
}
} // namespace

struct CascadePhaseProfile {
    using Clock = std::chrono::steady_clock;
    CascadeEngine::WorkProfile* profile;
    Clock::time_point last;
    size_t final_bucket;
    CascadePhaseProfile(CascadeEngine::WorkProfile& p, size_t final)
        : profile(nullptr), final_bucket(final) {
        static const bool enabled = std::getenv("WEVA_CASCADE_LOG") != nullptr;
        if (!enabled) return;
        profile = &p;
        last = Clock::now();
    }
    void lap(size_t bucket) {
        if (!profile) return;
        const auto now = Clock::now();
        profile->ms[bucket] += std::chrono::duration<double, std::milli>(now - last).count();
        last = now;
    }
    ~CascadePhaseProfile() { lap(final_bucket); }
};

namespace {

// UA < User < Author for normal declarations.
int compare_normal_origin(DeclarationOrigin a, DeclarationOrigin b) {
    int ia = static_cast<int>(a), ib = static_cast<int>(b);
    return ia < ib ? -1 : (ia > ib ? 1 : 0);
}
// REVERSED for !important: Author < User < UA.
int compare_important_origin(DeclarationOrigin a, DeclarationOrigin b) {
    int ia = static_cast<int>(a), ib = static_cast<int>(b);
    return ib < ia ? -1 : (ib > ia ? 1 : 0);
}
int cmp_int(int a, int b) { return a < b ? -1 : (a > b ? 1 : 0); }


// ASCII-only whitespace trim and case-insensitive compare, used by the
// @property pass. Kept local rather than shared: the value semantics here are
// CSS keyword matching, not general text handling.
std::string_view trim_ws(std::string_view s) {
    size_t b = 0, e = s.size();
    const auto ws = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
    };
    while (b < e && ws(s[b])) ++b;
    while (e > b && ws(s[e - 1])) --e;
    return s.substr(b, e - b);
}

bool iequals_ascii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}


// Replaces every shorthand declaration with its longhands, in place, keeping
// the surrounding order. The shorthand itself is DROPPED — that is what makes
// `{ padding: 5px; padding-left: 20px }` resolve by ordinary source order
// rather than by a shorthand-versus-longhand precedence rule.
//
// A shorthand whose value still contains var(), attr() or env() is left alone:
// the expander cannot tokenise an unresolved reference. compute() expands it.
//
// Done once per rule at compile time rather than once per element per pass.
// A shorthand that reached the computed style unexpanded — because its value
// carried var() at compile time — is expanded now that the reference is
// resolved. `border: 2px solid var(--cyan)` otherwise produced no border
// widths at all, and every card and chip using a themed border was 4px short.
// Order caveat: a longhand declared AFTER the shorthand in the same cascade
// has already been applied and is overwritten here; that is the one case the
// compile-time expansion gets right and this does not.
void expand_substituted_shorthands(const std::vector<std::pair<int, std::string>>& rewrites,
                                   ComputedStyle* out) {
    const auto& reg = CssPropertyRegistry::instance();
    std::vector<ShorthandLonghand> longhands;
    for (const auto& r : rewrites) {
        const std::string_view name = reg.name_of(r.first);
        if (name.empty() || !is_shorthand(name) || contains_substitution(r.second)) continue;
        longhands.clear();
        if (!expand_shorthand(name, r.second, &longhands)) continue;
        for (const ShorthandLonghand& lh : longhands) out->set(lh.property, lh.value);
    }
}

std::vector<Declaration> expand_declarations(const std::vector<Declaration>& source,
                                            std::string_view source_url = {}) {
    bool any = false;
    for (const Declaration& d : source) {
        if (is_shorthand(d.property) && !contains_substitution(d.value_text)) {
            any = true;
            break;
        }
    }
    if (!any && source_url.empty()) return source;

    std::vector<Declaration> out;
    out.reserve(source.size() + 8);
    std::vector<ShorthandLonghand> longhands;
    for (const Declaration& original : source) {
        Declaration rebased;
        const Declaration* input = &original;
        if (!source_url.empty() && original.property.compare(0, 2, "--") != 0 &&
            !contains_substitution(original.value_text)) {
            rebased = original;
            resolve_stylesheet_value_urls(&rebased.value_text, source_url);
            input = &rebased;
        }
        const Declaration& d = *input;
        if (contains_substitution(d.value_text)) {
            out.push_back(d);
            continue;
        }
        longhands.clear();
        if (!expand_shorthand(d.property, d.value_text, &longhands)) {
            out.push_back(d);
            continue;
        }
        // A malformed shorthand emits nothing AND is still dropped: the
        // declaration is invalid, so the affected longhands keep whatever an
        // earlier declaration gave them.
        for (const ShorthandLonghand& lh : longhands) {
            Declaration sub;
            sub.property = std::string(lh.property);
            sub.value_text = lh.value;
            sub.important = d.important;
            out.push_back(std::move(sub));
        }
    }
    return out;
}

} // namespace

CascadeKey CascadeKey::of(const MatchedDeclaration& m, uint64_t generation) {
    CascadeKey k;
    k.source_url = m.source_url;
    k.specificity = m.specificity;
    k.source_index = m.source_index;
    k.scope_distance = m.scope_distance;
    k.in_rule_index = m.in_rule_index;
    k.layer_ordinal = m.layer_ordinal;
    k.origin = m.origin;
    k.is_inline = m.is_inline;
    k.important = m.declaration && m.declaration->important;
    k.generation = generation;
    return k;
}

int compare_for_cascade(const MatchedDeclaration& x, const MatchedDeclaration& y) {
    return compare_for_cascade(CascadeKey::of(x, 0), CascadeKey::of(y, 0));
}

int compare_for_cascade(const CascadeKey& x, const CascadeKey& y) {
    // Earlier in the sorted list = lower precedence; the LAST entry wins.

    // Importance is the dominant axis.
    if (x.important != y.important) {
        return x.important ? 1 : -1;
    }

    // Within an importance class the origin ordering flips.
    if (x.important) {
        if (int o = compare_important_origin(x.origin, y.origin); o != 0) return o;
    } else {
        if (int o = compare_normal_origin(x.origin, y.origin); o != 0) return o;
    }

    // §6.1: a style attribute is settled before layers are looked at, for
    // both importances.
    if (x.is_inline != y.is_inline) return x.is_inline ? 1 : -1;

    // The layer axis. Normal: a LATER layer wins, and unlayered (the max
    // ordinal) beats every layered rule. Important: REVERSED — an EARLIER
    // layer wins, and unlayered LOSES to any layered !important.
    if (int l = cmp_int(x.layer_ordinal, y.layer_ordinal); l != 0) return x.important ? -l : l;

    if (int s = x.specificity.compare(y.specificity); s != 0) return s;
    if (int d = cmp_int(y.scope_distance, x.scope_distance); d != 0) return d;
    if (int i = cmp_int(x.source_index, y.source_index); i != 0) return i;
    return cmp_int(x.in_rule_index, y.in_rule_index);
}

void CascadeEngine::clear() {
    inline_declarations_.clear();
    inline_declaration_bytes_ = 0;
    ++container_generation_;
    rules_.clear();
    id_rules_.clear();
    class_rules_.clear();
    type_rules_.clear();
    universal_rules_.clear();
    candidate_rules_.clear();
    next_source_index_ = 0;
    container_queries_.clear();
    compiling_containers_.clear();
    compiling_scopes_.clear();
    compiling_scope_root_ = nullptr;
    property_registry_.clear();
    pseudo_rules_.clear();
    layer_names_.clear();
    layer_ranks_.clear();
    unsupported_at_rules_.clear();
    font_faces_.clear();
    keyframes_.clear();
    keyframe_priorities_.clear();
    layer_prefix_.clear();
    shape_cache_.clear();
    cache_unsafe_sibling_composition_ = false;
    sibling_context_class_keyed_ = true;
    cache_unsafe_has_ = false;
    cache_unsafe_scope_ = false;
    has_subject_reach_ = StateReach{};
    sibling_subject_reach_ = StateReach{};
    has_hover_dependency_ = false;
    has_active_dependency_ = false;
    sibling_hover_dependency_ = false;
    sibling_active_dependency_ = false;
    style_attribute_selectors_ = false;
    class_change_unbounded_ = false;
    ancestor_classes_.clear();
    sibling_classes_.clear();
    sibling_context_above_subject_ = false;
    uses_empty_ = false;
    counts_from_the_end_ = false;
    selector_inputs_ = {};
    hover_reach_ = StateReach{};
    active_reach_ = StateReach{};
    focus_within_reach_ = StateReach{};
    shape_key_folds_sibling_index_ = false;
    index_subject_reach_ = {};
    shape_key_folds_range_ = false;
    shape_key_folds_validity_ = false;
    shape_key_folds_default_ = false;
}

namespace {

constexpr uint64_t kFnvOffset = 14695981039346656037ULL;
constexpr uint64_t kFnvPrime = 1099511628211ULL;

uint64_t hash_str(std::string_view s) {
    uint64_t h = kFnvOffset;
    for (char c : s) {
        h ^= static_cast<unsigned char>(c);
        h *= kFnvPrime;
    }
    return h;
}

uint64_t hash_attribute(std::string_view name, uint64_t value_key) {
    // Hash each NAME/VALUE PAIR before combining attributes commutatively.
    // XORing names and values separately aliases swapped boolean attributes,
    // e.g. data-open=true,data-movable=false with open=false,movable=true.
    uint64_t h = hash_str(name);
    for (int i = 0; i < 8; ++i) {
        h ^= value_key & 255;
        h *= kFnvPrime;
        value_key >>= 8;
    }
    return h;
}

// Commutative XOR so the order tokens appear in the class attribute cannot
// shift the hash — `class="a b"` and `class="b a"` must share a key.
uint64_t hash_class_tokens(std::string_view classes) {
    uint64_t acc = 0;
    std::size_t i = 0;
    auto ws = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
    };
    while (i < classes.size()) {
        while (i < classes.size() && ws(classes[i])) ++i;
        std::size_t start = i;
        while (i < classes.size() && !ws(classes[i])) ++i;
        if (i > start) {
            const auto token = classes.substr(start, i - start);
            bool duplicate = false;
            // Classes are a set. XORing a repeated token twice cancelled it,
            // aliasing "panel chosen chosen" with "panel" in the match cache.
            size_t prior = classes.find(token);
            while (prior < start) {
                if ((prior == 0 || ws(classes[prior - 1])) &&
                    (prior + token.size() == classes.size() || ws(classes[prior + token.size()]))) {
                    duplicate = true;
                    break;
                }
                prior = classes.find(token, prior + 1);
            }
            if (!duplicate) acc ^= hash_str(token);
        }
    }
    return acc;
}

// Walks a compound sequence looking for constructs that make a per-element
// shape key unsound or incomplete.
void classify_selector(const CompoundSequence& seq, bool* unsafe_sibling,
                       bool* has_has, bool* folds_index, StateReach* hover,
                       StateReach* active, StateReach* focus_within, bool inside_has);

// Which compounds a `:hover` or `:active` sits on, so a pointer move only
// restyles what a rule could actually match.
//
// The boolean this replaces -- "does any rule mention :hover" -- was useless in
// practice, because the user-agent sheet has one such rule
// (`.ui-menu-item:hover`) and that single line turned the flag on for every
// document ever loaded. What matters is not whether SOME rule says :hover but
// whether one says it about THIS element.
//
// So the keys of the compound carrying the pseudo are recorded, and an element
// that shares none of them cannot change appearance when the pointer arrives.
// A compound with no key at all (a bare `:hover`, or `*:hover`) reaches
// everything and is recorded as such.
//
// `:hover` nested inside `:has()` is given the same treatment, but as belt and
// braces rather than because a test can catch it: the element whose style moves
// need not be a descendant of the hovered one, so these keys describe the wrong
// element -- and yet the keyed element is by definition in the hover chain, so
// the marking still lands, and a sheet containing `:has()` already takes the
// unscoped walk (see `scoped` in weva_c.cpp). Deleting the guard breaks no test
// today. It is here so that narrowing the `:has()` walk later cannot silently
// take this with it.
void collect_keys(const CompoundSelector& c, StateReach* reach) {
    bool keyed = false;
    for (const auto& part : c.parts) {
        switch (part->tag()) {
            case SimpleSelector::Tag::Class:
                reach->classes.insert(static_cast<const ClassSelector&>(*part).class_name);
                keyed = true;
                break;
            case SimpleSelector::Tag::Id:
                reach->ids.insert(static_cast<const IdSelector&>(*part).id);
                keyed = true;
                break;
            case SimpleSelector::Tag::Type:
                reach->tags.insert(static_cast<const TypeSelector&>(*part).tag_name);
                keyed = true;
                break;
            default:
                break;
        }
    }
    // `:hover` on its own, or hung off `*`, or off an attribute selector we do
    // not index: nothing narrows it, so it reaches everything.
    if (!keyed) reach->everything = true;
}

void classify_compound(const CompoundSelector& c, bool* unsafe_sibling,
                       bool* has_has, bool* folds_index, StateReach* hover,
                       StateReach* active, StateReach* focus_within, bool inside_has) {
    for (const auto& part : c.parts) {
        if (part->tag() != SimpleSelector::Tag::PseudoClass) continue;
        const auto& pc = static_cast<const PseudoClassSelector&>(*part);
        switch (pc.kind) {
            // Index-positional: the key must additionally fold sibling index
            // and count, or `li:nth-child(odd)` serves the first row's match
            // set to every identical sibling and zebra striping paints every
            // row.
            case PseudoClassKind::NthChild:
            case PseudoClassKind::NthLastChild:
            case PseudoClassKind::FirstChild:
            case PseudoClassKind::LastChild:
            case PseudoClassKind::OnlyChild:
            case PseudoClassKind::Empty:
                *folds_index = true;
                break;
            // Of-type pseudos depend on which TAGS precede the element, which
            // no per-element key can represent.
            case PseudoClassKind::FirstOfType:
            case PseudoClassKind::LastOfType:
            case PseudoClassKind::OnlyOfType:
            case PseudoClassKind::NthOfType:
            case PseudoClassKind::NthLastOfType:
                *unsafe_sibling = true;
                break;
            // :has() depends on DESCENDANT content the key cannot represent,
            // and a descendant mutation cannot invalidate an ancestor entry —
            // the key is a hash with no reverse index.
            case PseudoClassKind::Has:
                *has_has = true;
                break;
            // Not a cache-safety fact like the others: this is what a POINTER
            // MOVE can change. The keys come from the compound the pseudo sits
            // on, at whatever nesting depth it was found -- `.btn:not(:hover)`
            // is keyed on `.btn`, the same as `.btn:hover`.
            case PseudoClassKind::Hover:
                if (inside_has) hover->everything = true;
                else collect_keys(c, hover);
                break;
            case PseudoClassKind::Active:
                if (inside_has) active->everything = true;
                else collect_keys(c, active);
                break;
            case PseudoClassKind::FocusWithin:
                if (inside_has) focus_within->everything = true;
                else collect_keys(c, focus_within);
                break;
            default:
                break;
        }
        const bool nested_has = inside_has || pc.kind == PseudoClassKind::Has;
        for (const auto& inner : pc.inner_list) {
            classify_selector(*inner, unsafe_sibling, has_has, folds_index, hover, active, focus_within,
                              nested_has);
        }
        for (const auto& inner : pc.nth_of_filter) {
            // A filtered sibling rank depends on other siblings' matches,
            // not just this element's index/count. Their attributes or text
            // (:empty) can change while this element's shape stays equal.
            *unsafe_sibling = true;
            classify_selector(*inner, unsafe_sibling, has_has, folds_index, hover, active, focus_within,
                              nested_has);
        }
    }
}

void classify_selector(const CompoundSequence& seq, bool* unsafe_sibling,
                       bool* has_has, bool* folds_index, StateReach* hover,
                       StateReach* active, StateReach* focus_within, bool inside_has) {
    for (Combinator cb : seq.combinators) {
        // `p + p` / `p ~ p`: the match depends on preceding-sibling
        // composition, not just this element's own shape.
        if (cb == Combinator::AdjacentSibling || cb == Combinator::GeneralSibling) {
            *unsafe_sibling = true;
        }
    }
    for (size_t i = 0; i < seq.compounds.size(); ++i) {
        bool positional = false;
        classify_compound(seq.compounds[i], unsafe_sibling, has_has, &positional, hover, active, focus_within, inside_has);
        *folds_index = *folds_index || positional;
        // Only the subject's rank is in a shape key. A positional parent,
        // including one inside the :is() used for nesting, needs its own rank.
        if (positional && i + 1 < seq.compounds.size()) *unsafe_sibling = true;
    }
}

const Element* parent_el(const Element& e) {
    const Node* p = e.parent();
    return (p && p->is_element()) ? static_cast<const Element*>(p) : nullptr;
}

bool uses_default(const CompoundSequence& seq) {
    for (const auto& compound : seq.compounds) for (const auto& part : compound.parts) {
        if (part->tag() != SimpleSelector::Tag::PseudoClass) continue;
        const auto& pc = static_cast<const PseudoClassSelector&>(*part);
        if (pc.kind == PseudoClassKind::Default) return true;
        for (const auto& inner : pc.inner_list) if (uses_default(*inner)) return true;
        for (const auto& inner : pc.nth_of_filter) if (uses_default(*inner)) return true;
    }
    return false;
}

bool uses_range(const CompoundSequence& seq) {
    for (const auto& compound : seq.compounds) for (const auto& part : compound.parts) {
        if (part->tag() != SimpleSelector::Tag::PseudoClass) continue;
        const auto& pc = static_cast<const PseudoClassSelector&>(*part);
        if (pc.kind == PseudoClassKind::InRange || pc.kind == PseudoClassKind::OutOfRange) return true;
        for (const auto& inner : pc.inner_list) if (uses_range(*inner)) return true;
        for (const auto& inner : pc.nth_of_filter) if (uses_range(*inner)) return true;
    }
    return false;
}

bool uses_validity(const CompoundSequence& seq) {
    for (const auto& compound : seq.compounds) for (const auto& part : compound.parts) {
        if (part->tag() != SimpleSelector::Tag::PseudoClass) continue;
        const auto& pc = static_cast<const PseudoClassSelector&>(*part);
        if (pc.kind == PseudoClassKind::Valid || pc.kind == PseudoClassKind::Invalid) return true;
        for (const auto& inner : pc.inner_list) if (uses_validity(*inner)) return true;
        for (const auto& inner : pc.nth_of_filter) if (uses_validity(*inner)) return true;
    }
    return false;
}

// A relational selector does not depend on every kind of input. In
// particular body:has(#launcher[open]) must not turn button hover elsewhere
// into a document-wide restyle. Inline styles cannot change a selector match
// unless an attribute selector explicitly reads the style attribute.
//
// `inputs` also gets the attributes a pseudo-class reads off the element while
// matching. The ones read through ElementState or a form_*_selector_state are
// not listed: those results are folded into the match-cache key themselves.
void mutation_dependencies(const CompoundSequence& seq, bool inside_has,
                           bool* hover, bool* active, bool* style_attribute,
                           SelectorMatchInputs* inputs = nullptr) {
    for (const auto& compound : seq.compounds) for (const auto& part : compound.parts) {
        if (inputs && part->tag() == SimpleSelector::Tag::Id)
            inputs->ids.insert(static_cast<const IdSelector&>(*part).id);
        if (part->tag() == SimpleSelector::Tag::Attribute) {
            const auto& attr = static_cast<const AttributeSelector&>(*part);
            if (attr.name == "style") *style_attribute = true;
            if (inputs) {
                inputs->attributes.insert(attr.name);
                if (attr.op == AttributeOperator::Equals && !attr.case_insensitive)
                    inputs->exact_values[attr.name].insert(attr.value);
                else if (attr.op != AttributeOperator::Exists)
                    inputs->full_values.insert(attr.name);
            }
        }
        if (part->tag() != SimpleSelector::Tag::PseudoClass) continue;
        const auto& pc = static_cast<const PseudoClassSelector&>(*part);
        if (inside_has && pc.kind == PseudoClassKind::Hover) *hover = true;
        if (inside_has && pc.kind == PseudoClassKind::Active) *active = true;
        if (inputs) {
            const auto reads = [&](std::initializer_list<const char*> names) {
                for (const char* name : names) {
                    inputs->attributes.insert(name);
                    inputs->full_values.insert(name);
                }
            };
            switch (pc.kind) {
                case PseudoClassKind::Lang: reads({"lang"}); break;
                case PseudoClassKind::Dir: reads({"dir"}); break;
                case PseudoClassKind::Link:
                case PseudoClassKind::AnyLink: inputs->attributes.insert("href"); break;
                case PseudoClassKind::Required:
                case PseudoClassKind::Optional: reads({"required", "type"}); break;
                case PseudoClassKind::ReadOnly:
                case PseudoClassKind::ReadWrite: reads({"contenteditable", "disabled", "readonly", "type"}); break;
                default: break;
            }
        }
        const bool nested = inside_has || pc.kind == PseudoClassKind::Has;
        for (const auto& inner : pc.inner_list)
            mutation_dependencies(*inner, nested, hover, active, style_attribute, inputs);
        for (const auto& inner : pc.nth_of_filter)
            mutation_dependencies(*inner, nested, hover, active, style_attribute, inputs);
    }
}

void collect_ancestor_classes(const CompoundSequence& seq, bool nested,
                             std::set<std::string, std::less<>>* classes, bool* unbounded) {
    for (size_t i = 0; i < seq.compounds.size(); ++i) for (const auto& part : seq.compounds[i].parts) {
        if (part->tag() == SimpleSelector::Tag::Class && (nested || i + 1 < seq.compounds.size()))
            classes->insert(static_cast<const ClassSelector&>(*part).class_name);
        if (part->tag() == SimpleSelector::Tag::Attribute &&
            static_cast<const AttributeSelector&>(*part).name == "class") *unbounded = true;
        if (part->tag() != SimpleSelector::Tag::PseudoClass) continue;
        const auto& pseudo = static_cast<const PseudoClassSelector&>(*part);
        for (const auto& inner : pseudo.inner_list) collect_ancestor_classes(*inner, true, classes, unbounded);
        for (const auto& inner : pseudo.nth_of_filter) collect_ancestor_classes(*inner, true, classes, unbounded);
    }
}

// Classes a class change must not touch for it to stay off siblings: every
// class in a compound left of a sibling combinator, and every class nested in
// a pseudo-class on such a compound (or anywhere under one).
void collect_sibling_classes(const CompoundSequence& seq, bool nested,
                             std::set<std::string, std::less<>>* classes) {
    size_t last_sibling = 0;
    bool any_sibling = false;
    for (size_t i = 0; i < seq.combinators.size(); ++i) {
        if (seq.combinators[i] == Combinator::AdjacentSibling ||
            seq.combinators[i] == Combinator::GeneralSibling) {
            last_sibling = i;
            any_sibling = true;
        }
    }
    for (size_t i = 0; i < seq.compounds.size(); ++i) {
        const bool left_of_sibling = nested || (any_sibling && i <= last_sibling);
        for (const auto& part : seq.compounds[i].parts) {
            if (part->tag() == SimpleSelector::Tag::Class && left_of_sibling)
                classes->insert(static_cast<const ClassSelector&>(*part).class_name);
            if (part->tag() != SimpleSelector::Tag::PseudoClass) continue;
            const auto& pseudo = static_cast<const PseudoClassSelector&>(*part);
            for (const auto& inner : pseudo.inner_list) collect_sibling_classes(*inner, left_of_sibling, classes);
            for (const auto& inner : pseudo.nth_of_filter) collect_sibling_classes(*inner, true, classes);
        }
    }
}

bool positional_kind(PseudoClassKind kind) {
    switch (kind) {
        case PseudoClassKind::NthChild: case PseudoClassKind::NthLastChild:
        case PseudoClassKind::FirstChild: case PseudoClassKind::LastChild:
        case PseudoClassKind::OnlyChild: case PseudoClassKind::Empty:
            return true;
        default:
            return false;
    }
}

bool of_type_kind(PseudoClassKind kind) {
    switch (kind) {
        case PseudoClassKind::FirstOfType: case PseudoClassKind::LastOfType:
        case PseudoClassKind::OnlyOfType: case PseudoClassKind::NthOfType:
        case PseudoClassKind::NthLastOfType:
            return true;
        default:
            return false;
    }
}

// No sibling combinator, of-type or positional pseudo anywhere inside.
bool sibling_free(const CompoundSequence& seq) {
    for (Combinator cb : seq.combinators)
        if (cb == Combinator::AdjacentSibling || cb == Combinator::GeneralSibling) return false;
    for (const auto& compound : seq.compounds) for (const auto& part : compound.parts) {
        if (part->tag() != SimpleSelector::Tag::PseudoClass) continue;
        const auto& pseudo = static_cast<const PseudoClassSelector&>(*part);
        if (positional_kind(pseudo.kind) || of_type_kind(pseudo.kind)) return false;
        for (const auto& inner : pseudo.inner_list) if (!sibling_free(*inner)) return false;
        for (const auto& inner : pseudo.nth_of_filter) if (!sibling_free(*inner)) return false;
    }
    return true;
}

// See `sibling_context_class_keyed_`.
bool sibling_class_keyed(const CompoundSequence& seq) {
    for (size_t i = 0; i < seq.combinators.size(); ++i) {
        if (seq.combinators[i] != Combinator::AdjacentSibling &&
            seq.combinators[i] != Combinator::GeneralSibling) continue;
        bool has_class = false;
        for (const auto& part : seq.compounds[i].parts)
            if (part->tag() == SimpleSelector::Tag::Class) has_class = true;
        if (!has_class) return false;
    }
    for (size_t i = 0; i < seq.compounds.size(); ++i) for (const auto& part : seq.compounds[i].parts) {
        if (part->tag() != SimpleSelector::Tag::PseudoClass) continue;
        const auto& pseudo = static_cast<const PseudoClassSelector&>(*part);
        if (of_type_kind(pseudo.kind)) return false;
        if (positional_kind(pseudo.kind) && i + 1 < seq.compounds.size()) return false;
        // `:nth-last-child(1 of [src=x])` counts siblings by what they carry,
        // FOLLOWING ones included: no preceding-sibling class test sees that.
        if (!pseudo.nth_of_filter.empty()) return false;
        for (const auto& inner : pseudo.inner_list) if (!sibling_free(*inner)) return false;
        for (const auto& inner : pseudo.nth_of_filter) if (!sibling_free(*inner)) return false;
    }
    return true;
}

// A sibling combinator left of a descendant or child one: `.on ~ .panel .title`
// reads the siblings of the subject's ancestors.
bool sibling_above_subject(const CompoundSequence& seq) {
    bool sibling = false;
    for (Combinator cb : seq.combinators) {
        if (cb == Combinator::AdjacentSibling || cb == Combinator::GeneralSibling) sibling = true;
        else if (sibling) return true;
    }
    return false;
}

bool counts_from_the_end(const CompoundSequence& seq) {
    for (const auto& compound : seq.compounds) for (const auto& part : compound.parts) {
        if (part->tag() != SimpleSelector::Tag::PseudoClass) continue;
        const auto& pseudo = static_cast<const PseudoClassSelector&>(*part);
        if (pseudo.kind == PseudoClassKind::NthLastChild && !pseudo.nth_of_filter.empty()) return true;
        for (const auto& inner : pseudo.inner_list) if (counts_from_the_end(*inner)) return true;
        for (const auto& inner : pseudo.nth_of_filter) if (counts_from_the_end(*inner)) return true;
    }
    return false;
}

bool sequence_uses_empty(const CompoundSequence& seq) {
    for (const auto& compound : seq.compounds) {
        for (const auto& part : compound.parts) {
            if (part->tag() != SimpleSelector::Tag::PseudoClass) continue;
            const auto& pseudo = static_cast<const PseudoClassSelector&>(*part);
            if (pseudo.kind == PseudoClassKind::Empty) return true;
            for (const auto& inner : pseudo.inner_list) if (sequence_uses_empty(*inner)) return true;
            for (const auto& inner : pseudo.nth_of_filter) if (sequence_uses_empty(*inner)) return true;
        }
    }
    return false;
}

} // namespace

bool CascadeEngine::class_change_reaches_siblings(std::string_view before, std::string_view after) const {
    if (class_change_unbounded_ || cache_unsafe_has_ || cache_unsafe_scope_) return true;
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; };
    const auto contains = [&](std::string_view list, std::string_view token) {
        size_t at = 0;
        while (at < list.size()) {
            while (at < list.size() && space(list[at])) ++at;
            const size_t start = at;
            while (at < list.size() && !space(list[at])) ++at;
            if (list.substr(start, at - start) == token) return true;
        }
        return false;
    };
    const auto reaches = [&](std::string_view from, std::string_view to) {
        size_t at = 0;
        while (at < from.size()) {
            while (at < from.size() && space(from[at])) ++at;
            const size_t start = at;
            while (at < from.size() && !space(from[at])) ++at;
            const auto token = from.substr(start, at - start);
            if (!token.empty() && sibling_classes_.count(token) && !contains(to, token)) return true;
        }
        return false;
    };
    return reaches(before, after) || reaches(after, before);
}

bool CascadeEngine::preceding_sibling_may_match(const Element& e) const {
    const Node* parent = e.parent();
    if (!parent) return false;
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; };
    for (const auto& child : parent->children()) {
        if (child.get() == &e) return false;
        if (!child->is_element()) continue;
        const std::string_view list = static_cast<const Element&>(*child).get_attribute("class");
        size_t at = 0;
        while (at < list.size()) {
            while (at < list.size() && space(list[at])) ++at;
            const size_t start = at;
            while (at < list.size() && !space(list[at])) ++at;
            const auto token = list.substr(start, at - start);
            if (!token.empty() && sibling_classes_.count(token)) return true;
        }
    }
    return false;
}

bool CascadeEngine::sibling_context_may_match(const Element& e) const {
    for (const Element* at = &e; at; at = sibling_context_above_subject_ ? parent_el(*at) : nullptr)
        if (preceding_sibling_may_match(*at)) return true;
    return false;
}

bool CascadeEngine::attribute_change_observable(std::string_view name) const {
    // What ElementState and the form pseudo-classes are derived from.
    static constexpr std::string_view kStateInputs[] = {
        "checked", "command", "commandfor", "disabled", "form", "id", "max", "maxlength", "min",
        "minlength", "multiple", "name", "open", "pattern", "placeholder", "popover", "readonly",
        "required", "selected", "size", "step", "type", "value",
    };
    return match_attribute_observable(name) ||
           std::find(std::begin(kStateInputs), std::end(kStateInputs), name) != std::end(kStateInputs);
}

bool CascadeEngine::class_change_is_local(std::string_view before, std::string_view after) const {
    if (class_change_unbounded_ || cache_unsafe_has_ || cache_unsafe_scope_) return false;
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; };
    const auto contains = [&](std::string_view list, std::string_view token) {
        size_t at = 0;
        while (at < list.size()) {
            while (at < list.size() && space(list[at])) ++at;
            const size_t start = at;
            while (at < list.size() && !space(list[at])) ++at;
            if (list.substr(start, at - start) == token) return true;
        }
        return false;
    };
    const auto unchanged = [&](std::string_view from, std::string_view to) {
        size_t at = 0;
        while (at < from.size()) {
            while (at < from.size() && space(from[at])) ++at;
            const size_t start = at;
            while (at < from.size() && !space(from[at])) ++at;
            const auto token = from.substr(start, at - start);
            if (ancestor_classes_.count(token) && !contains(to, token)) return false;
        }
        return true;
    };
    return unchanged(before, after) && unchanged(after, before);
}

bool CascadeEngine::match_attribute_observable(std::string_view name) const {
    return selector_inputs_.attributes.count(name) != 0;
}

uint64_t CascadeEngine::try_compute_shape_key(const Element& e,
                                              const ElementStateProvider& state) const {
    // 0 means "do not cache". Every opt-out below exists because sharing would
    // otherwise serve one element's match set to a genuinely different element.

    // Sibling composition and :has() are unrepresentable in a per-element key.
    // Sibling composition is unrepresentable in the key, but when every
    // sibling selector needs a class on the preceding sibling, an element
    // with no such sibling matches none of them and keys like any other.
    // One `.layer.solo ~ div` rule otherwise took every div in a game HUD
    // out of the cache.
    if (cache_unsafe_sibling_composition_ && state_observable(sibling_subject_reach_, e) &&
        (!sibling_context_class_keyed_ || sibling_context_may_match(e))) return 0;
    if (cache_unsafe_scope_) return 0;
    // A :has-dependent rule can affect only its rightmost subject. Elements
    // excluded by every such subject's mandatory keys still use the ordinary
    // input-keyed cache. Unkeyed/nested subjects conservatively reach everyone.
    if (cache_unsafe_has_ && state_observable(has_subject_reach_, e)) return 0;

    uint64_t h = kFnvOffset;
    const bool reads_id_attribute = selector_inputs_.attributes.count("id") != 0;
    const auto id_key = [&](const Element& element) -> uint64_t {
        // Action handles often have unique IDs that no CSS selector reads.
        // Such IDs cannot distinguish stylesheet match lists. Attribute
        // selectors still need the full value AND presence (including id="").
        if (reads_id_attribute)
            return hash_str(element.id()) ^ (element.has_attribute("id") ? kFnvPrime : 0);
        return selector_inputs_.ids.count(element.id()) ? hash_str(element.id()) : 0;
    };
    const bool reads_class_attribute = selector_inputs_.attributes.count("class") != 0;
    const auto class_key = [&](const Element& element) -> uint64_t {
        // `.a` reads a set of names, [class^=a] the text as it was written.
        if (reads_class_attribute)
            return hash_str(element.class_name()) ^ (element.has_attribute("class") ? kFnvPrime : 0);
        return hash_class_tokens(element.class_name());
    };
    const auto attribute_value_key = [&](std::string_view name, std::string_view value) {
        // For exact-match selectors, every unmentioned value has the same
        // (false) match result. Presence is still folded separately by the
        // attribute name.
        if (!selector_inputs_.full_values.count(name)) {
            const auto values = selector_inputs_.exact_values.find(name);
            if (values == selector_inputs_.exact_values.end() || !values->second.count(value))
                return uint64_t{0};
        }
        return hash_str(value);
    };
    if (shape_key_folds_validity_) { h ^= form_validity_selector_state(e); h *= kFnvPrime; }
    if (shape_key_folds_range_) { h ^= form_range_selector_state(e); h *= kFnvPrime; }
    if (shape_key_folds_default_) { h ^= static_cast<uint64_t>(form_is_default(e)); h *= kFnvPrime; }
    if (!container_queries_.empty()) {
        h ^= container_provider_ ? container_provider_->version(e) : 0;
        h *= kFnvPrime;
    }
    h ^= hash_str(e.tag_name()); h *= kFnvPrime;
    h ^= id_key(e);             h *= kFnvPrime;
    h ^= class_key(e);          h *= kFnvPrime;

    // Attributes fold NAME AND VALUE: [data-state="open"] and
    // [data-state="closed"] must not share a key. class/id are folded above.
    // Only those a selector reads: a bar's aria-valuenow changes every frame,
    // and each value would leave a match list behind for the whole subtree.
    uint64_t attr_hash = 0;
    const AttributeMap& attrs = e.attributes();
    for (std::size_t i = 0; i < attrs.size(); ++i) {
        std::string_view n = attrs.name_at(i);
        if (n == "class" || n == "id" || !match_attribute_observable(n)) continue;
        attr_hash ^= hash_attribute(n, attribute_value_key(n, attrs.value_at(i)));
    }
    h ^= attr_hash; h *= kFnvPrime;

    // Index-positional pseudos need sibling position folded in.
    if (shape_key_folds_sibling_index_ && state_observable(index_subject_reach_, e)) {
        const Node* p = e.parent();
        int index = 0, count = 0;
        if (p) {
            for (const auto& c : p->children()) {
                if (!c->is_element()) continue;
                ++count;
                if (c.get() == &e) index = count;
            }
        }
        h ^= static_cast<uint64_t>(index) * 2654435761ULL; h *= kFnvPrime;
        h ^= static_cast<uint64_t>(count) * 40503ULL;      h *= kFnvPrime;
        h ^= static_cast<uint64_t>(e.children().size()) * 2246822519ULL;
        h *= kFnvPrime;
    }

    // The FULL ancestor chain, plus ancestor state bits.
    //
    // The parent's own match set is not enough: a rule like `.parent #c`
    // matches only the descendant, so flipping the ancestor between `.parent`
    // and `.other` leaves the ancestor's own matches unchanged while changing
    // the child's. Likewise `div:hover span` puts the state on the LEFT of a
    // combinator, so the span's own state is irrelevant but the parent's is not.
    for (const Element* a = parent_el(e); a; a = parent_el(*a)) {
        if (shape_key_folds_validity_) { h ^= form_validity_selector_state(*a); h *= kFnvPrime; }
        if (shape_key_folds_range_) { h ^= form_range_selector_state(*a); h *= kFnvPrime; }
        if (shape_key_folds_default_) { h ^= static_cast<uint64_t>(form_is_default(*a)); h *= kFnvPrime; }
        // Multiplied apart like the element's own: <header class=header> and
        // <footer class=footer> XOR to the same zero.
        uint64_t anc = hash_str(a->tag_name()); anc *= kFnvPrime;
        anc ^= id_key(*a);                      anc *= kFnvPrime;
        anc ^= class_key(*a);                   anc *= kFnvPrime;
        anc ^= static_cast<uint64_t>(state.state_of(*a)) * 2654435761ULL;
        // An ancestor's OTHER attributes, for the same reason the element's own
        // are folded: `select[size] option` matches on the parent's attribute,
        // so a <select> and a <select size=3> that fold alike hand their
        // options the same match set. That is what made a list box's options
        // vanish -- they took `display: none` from a plain select's option,
        // computed earlier in the same document, and generated no boxes at all.
        const AttributeMap& ancestor_attrs = a->attributes();
        for (std::size_t i = 0; i < ancestor_attrs.size(); ++i) {
            const std::string_view n = ancestor_attrs.name_at(i);
            if (n == "class" || n == "id" || !match_attribute_observable(n)) continue;
            anc ^= hash_attribute(n, attribute_value_key(n, ancestor_attrs.value_at(i)));
        }
        h ^= anc;
        h *= kFnvPrime;
    }

    // The element's own state bits.
    h ^= static_cast<uint64_t>(state.state_of(e)) * 40503ULL;
    h *= kFnvPrime;

    return h == 0 ? 1 : h;   // never collide with the "do not cache" sentinel
}

namespace {

std::string_view trim_ascii(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\n' || s[b] == '\r')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\n' ||
                     s[e - 1] == '\r')) {
        --e;
    }
    return s.substr(b, e - b);
}

// Nested style selectors use their parent list as an :is() anchor. Scoped
// selectors without a style parent use a zero-specificity scope-root anchor.
// Tokenize so quoted attributes and escaped identifiers cannot look like & or
// :scope, and keep authored text for cascade inspection.
bool parse_scoped_selector(std::string_view text, bool relative, CompiledSelector* out,
                           const std::vector<std::string>* nesting = nullptr,
                           std::string* resolved = nullptr) {
    if (trim_ascii(text).empty()) return false;
    SelectorParseError error;
    if (!relative && !nesting && text.find('&') == std::string_view::npos) {
        if (resolved) *resolved = text;
        return parse_selector(text, out, &error);
    }
    // Repeated & references can multiply an already expanded selector. Bound
    // generated text, like the parser's rule-depth bound, before allocating it.
    constexpr size_t kMaxExpandedSelector = 65536;
    std::string anchor = ":where(:scope)";
    if (nesting) {
        anchor = ":is(";
        for (const auto& parent : *nesting) {
            CompiledSelector selector;
            SelectorParseError parse_error;
            // & cannot represent pseudo-elements, including their specificity.
            // Declaration runs use the original list and retain those pseudos.
            if (!parse_selector(parent, &selector, &parse_error) || selector.sequence.pseudo_element()) continue;
            if (anchor.size() + parent.size() + 2 > kMaxExpandedSelector) return false;
            if (anchor.size() > 4) anchor += ',';
            anchor += parent;
        }
        if (anchor.size() == 4) anchor = ":not(*)";
        else anchor += ')';
    }
    std::vector<CssToken> tokens;
    CssParseError token_error;
    if (!CssTokenizer(text).tokenize(&tokens, &token_error)) return false;
    std::string rewritten;
    int brackets = 0;
    bool anchored = false;
    for (size_t i = 0; i < tokens.size(); ++i) {
        const auto& token = tokens[i];
        if (token.kind == CssTokenKind::LBracket) ++brackets;
        if (token.kind == CssTokenKind::RBracket) --brackets;
        if (brackets == 0 && token.kind == CssTokenKind::Delim && token.text == "&") {
            if (rewritten.size() + anchor.size() > kMaxExpandedSelector) return false;
            rewritten += anchor;
            anchored = true;
        } else {
            if (!nesting && brackets == 0 && token.kind == CssTokenKind::Colon && i + 1 < tokens.size() &&
                tokens[i + 1].kind == CssTokenKind::Ident) {
                std::string name = tokens[i + 1].text;
                for (char& c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                if (name == "scope") anchored = true;
            }
            rewritten += css_token_source(token);
        }
        if (rewritten.size() > kMaxExpandedSelector) return false;
    }
    const char first = trim_ascii(text).front();
    const bool leading_combinator = first == '>' || first == '+' || first == '~';
    if ((relative || nesting) && (!anchored || leading_combinator)) {
        if (rewritten.size() + anchor.size() + 1 > kMaxExpandedSelector) return false;
        rewritten.insert(0, anchor + " ");
    }
    if (!parse_selector(rewritten, out, &error)) return false;
    if (resolved) *resolved = rewritten;
    out->source_text = std::string(trim_ascii(text));
    return true;
}

// Unlike :is(), scope-start and scope-end are unforgiving lists. A malformed
// group must discard the whole @scope, never turn it into an unbounded scope.
bool parse_scope_group(const std::vector<CssToken>& tokens, size_t* at, bool relative,
                       std::vector<CompiledSelector>* selectors,
                       const std::vector<std::string>* nesting = nullptr) {
    if (tokens[*at].kind != CssTokenKind::LParen) return false;
    ++*at;
    int depth = 0;
    std::string selector;
    for (; *at < tokens.size(); ++*at) {
        const auto& token = tokens[*at];
        if (token.kind == CssTokenKind::Eof) return false;
        const bool end = depth == 0 && token.kind == CssTokenKind::RParen;
        if (end || (depth == 0 && token.kind == CssTokenKind::Comma)) {
            CompiledSelector compiled;
            if (!parse_scoped_selector(selector, relative, &compiled, nesting) ||
                compiled.sequence.pseudo_element()) return false;
            selectors->push_back(std::move(compiled));
            selector.clear();
            if (end) { ++*at; return true; }
            continue;
        }
        if (token.kind == CssTokenKind::LParen || token.kind == CssTokenKind::Function ||
            token.kind == CssTokenKind::LBracket) ++depth;
        if (token.kind == CssTokenKind::RParen || token.kind == CssTokenKind::RBracket) --depth;
        if (depth < 0) return false;
        selector += css_token_source(token);
    }
    return false;
}

bool parse_scope_prelude(std::string_view text, bool nested,
                         std::vector<CompiledSelector>* roots,
                         std::vector<CompiledSelector>* limits,
                         const std::vector<std::string>* nesting) {
    std::vector<CssToken> tokens;
    CssParseError error;
    if (!CssTokenizer(text).tokenize(&tokens, &error)) return false;
    size_t at = 0;
    const auto skip = [&] {
        while (at < tokens.size() && tokens[at].kind == CssTokenKind::Whitespace) ++at;
    };
    skip();
    if (tokens[at].kind == CssTokenKind::LParen) {
        if (!parse_scope_group(tokens, &at, nested, roots, nesting)) return false;
        skip();
    }
    if (tokens[at].kind == CssTokenKind::Eof) return true;
    std::string keyword = tokens[at].text;
    for (char& c : keyword) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (tokens[at].kind != CssTokenKind::Ident || keyword != "to") return false;
    ++at;
    skip();
    if (!parse_scope_group(tokens, &at, true, limits)) return false;
    skip();
    return tokens[at].kind == CssTokenKind::Eof;
}

} // namespace

// The ordinal for a layer name, registering it at the end if this is the first
// time it has been named. First mention fixes the order; reopening a layer
// later does not move it.
int CascadeEngine::layer_ordinal_for(std::string_view name) {
    for (size_t i = 0; i < layer_names_.size(); ++i) {
        if (layer_names_[i] == name) return static_cast<int>(i);
    }
    layer_names_.emplace_back(name);
    return static_cast<int>(layer_names_.size() - 1);
}

std::vector<size_t> CascadeEngine::layer_path(int ordinal) const {
    std::vector<size_t> path;
    if (ordinal != kUnlayeredOrdinal) {
        const std::string_view full = layer_names_[static_cast<size_t>(ordinal)];
        for (size_t end = 0; end < full.size(); ++end) {
            end = std::min(full.find('.', end), full.size());
            const std::string_view prefix = full.substr(0, end);
            // `@layer a.b` is a first mention of `a` as well.
            const auto mentions = [&](const std::string& name) {
                return name.compare(0, prefix.size(), prefix) == 0 &&
                       (name.size() == prefix.size() || name[prefix.size()] == '.');
            };
            const auto first = std::find_if(layer_names_.begin(), layer_names_.end(), mentions);
            path.push_back(static_cast<size_t>(first - layer_names_.begin()));
        }
    }
    path.push_back(static_cast<size_t>(-1));
    return path;
}

void CascadeEngine::rank_layers() {
    std::vector<std::pair<std::vector<size_t>, size_t>> order;
    for (size_t i = 0; i < layer_names_.size(); ++i) order.emplace_back(layer_path(static_cast<int>(i)), i);
    std::sort(order.begin(), order.end());
    layer_ranks_.resize(order.size());
    for (size_t i = 0; i < order.size(); ++i) layer_ranks_[order[i].second] = static_cast<int>(i);
}

bool CascadeEngine::state_observable(const StateReach& reach, const Element& e) const {
    if (reach.everything) return true;
    if (reach.empty()) return false;
    if (!reach.tags.empty() && reach.tags.count(e.tag_name())) return true;
    if (!reach.ids.empty()) {
        const std::string_view id = e.id();
        if (!id.empty() && reach.ids.count(std::string(id))) return true;
    }
    if (!reach.classes.empty()) {
        // Walked rather than set-intersected: an element carries a handful of
        // classes and this runs once per element of a hover chain, which is a
        // depth, not a tree.
        for (const std::string_view c : e.class_list()) {
            if (reach.classes.count(std::string(c))) return true;
        }
    }
    return false;
}

bool CascadeEngine::sibling_subject_in_subtree(const Element& element) const {
    if (state_observable(sibling_subject_reach_, element)) return true;
    for (const auto& child : element.children())
        if (child->is_element() && sibling_subject_in_subtree(static_cast<const Element&>(*child))) return true;
    return false;
}

void CascadeEngine::index_rule(size_t index) {
    const auto& sequence = rules_[index].selector.sequence;
    if (!sequence.compounds.empty()) {
        const auto& subject = sequence.compounds.back();
        // A literal outside :is/:not/:has is required by every matching path.
        // Do not infer requirements from alternatives or ancestor compounds.
        for (const auto& part : subject.parts) if (part->tag() == SimpleSelector::Tag::Id) {
            id_rules_[static_cast<const IdSelector&>(*part).id].push_back(index);
            return;
        }
        for (const auto& part : subject.parts) if (part->tag() == SimpleSelector::Tag::Class) {
            class_rules_[static_cast<const ClassSelector&>(*part).class_name].push_back(index);
            return;
        }
        for (const auto& part : subject.parts) if (part->tag() == SimpleSelector::Tag::Type) {
            type_rules_[static_cast<const TypeSelector&>(*part).tag_name].push_back(index);
            return;
        }
    }
    universal_rules_.push_back(index);
}

void CascadeEngine::compile_declarations(const Rule& rule,
                                          const std::vector<Declaration>& declarations,
                                          std::vector<CompiledSelector> selectors,
                                          DeclarationOrigin origin, int* source_index,
                                          int layer_ordinal) {
    for (auto& cs : selectors) {
        collect_ancestor_classes(cs.sequence, false, &ancestor_classes_, &class_change_unbounded_);
        collect_sibling_classes(cs.sequence, false, &sibling_classes_);
        uses_empty_ = uses_empty_ || sequence_uses_empty(cs.sequence);
        counts_from_the_end_ = counts_from_the_end_ || counts_from_the_end(cs.sequence);
        // Classify BEFORE moving: the shape cache's soundness depends
        // on spotting sibling-composition and :has() selectors anywhere
        // in the sheet.
        bool selector_has = false, selector_sibling = false, selector_index = false;
        classify_selector(cs.sequence, &selector_sibling,
                          &selector_has, &selector_index,
                          &hover_reach_, &active_reach_, &focus_within_reach_, false);
        shape_key_folds_sibling_index_ = shape_key_folds_sibling_index_ || selector_index;
        if (selector_index && !cs.sequence.compounds.empty())
            collect_keys(cs.sequence.compounds.back(), &index_subject_reach_);
        cache_unsafe_sibling_composition_ = cache_unsafe_sibling_composition_ || selector_sibling;
        if (selector_sibling && !sibling_class_keyed(cs.sequence)) sibling_context_class_keyed_ = false;
        sibling_context_above_subject_ = sibling_context_above_subject_ || sibling_above_subject(cs.sequence);
        if (selector_sibling && !cs.sequence.compounds.empty())
            collect_keys(cs.sequence.compounds.back(), &sibling_subject_reach_);
        mutation_dependencies(cs.sequence, false, &has_hover_dependency_,
                              &has_active_dependency_, &style_attribute_selectors_, &selector_inputs_);
        if (selector_sibling)
            mutation_dependencies(cs.sequence, true, &sibling_hover_dependency_,
                                  &sibling_active_dependency_, &style_attribute_selectors_);
        cache_unsafe_has_ = cache_unsafe_has_ || selector_has;
        if (selector_has && !cs.sequence.compounds.empty())
            collect_keys(cs.sequence.compounds.back(), &has_subject_reach_);
        shape_key_folds_range_ = shape_key_folds_range_ || uses_range(cs.sequence);
        shape_key_folds_validity_ = shape_key_folds_validity_ || uses_validity(cs.sequence);
        shape_key_folds_default_ = shape_key_folds_default_ || uses_default(cs.sequence);
        const std::string* pseudo = cs.sequence.pseudo_element();
        std::string pseudo_name = pseudo ? *pseudo : std::string();
        CompiledRule cr;
        cr.selector = std::move(cs);
        cr.rule = &rule;
        cr.origin = origin;
        cr.source_index = (*source_index)++;
        cr.layer_ordinal = layer_ordinal;
        cr.container_conditions = compiling_containers_;
        cr.scopes = compiling_scopes_;
        cr.declarations = expand_declarations(declarations, rule.source_url);
        if (!pseudo_name.empty()) {
            pseudo_rules_[pseudo_name].push_back(std::move(cr));
        } else {
            rules_.push_back(std::move(cr));
            index_rule(rules_.size() - 1);
        }
    }
}

void CascadeEngine::compile_group(const GenericAtRule& rule, DeclarationOrigin origin,
                                  int* source_index, int layer_ordinal,
                                  const std::vector<std::string>* nesting) {
    // Group declarations match the nearest style parent exactly. Within
    // @scope, declarations without a style parent match :where(:scope).
    const std::vector<std::string> scope_selector{":where(:scope)"};
    const auto* parent = nesting ? nesting : (rule.name == "scope" ? &scope_selector : nullptr);
    if (parent && !rule.declarations.empty()) {
        std::vector<CompiledSelector> selectors;
        for (const auto& text : *parent) {
            CompiledSelector selector;
            SelectorParseError error;
            if (parse_selector(text, &selector, &error)) selectors.push_back(std::move(selector));
        }
        compile_declarations(rule, rule.declarations, std::move(selectors), origin, source_index, layer_ordinal);
    }
    compile_rules(rule.nested_rules, origin, source_index, layer_ordinal, nesting, rule.name == "scope");
}

void CascadeEngine::compile_rules(const std::vector<RulePtr>& rules, DeclarationOrigin origin,
                                  int* source_index, int layer_ordinal,
                                  const std::vector<std::string>* nesting, bool scope_declarations) {
    for (const auto& r : rules) {
        if (r->kind() == RuleKind::Style) {
            const auto* sr = static_cast<const StyleRule*>(r.get());
            std::vector<std::string> resolved;
            std::vector<CompiledSelector> selectors;
            bool valid = true;
            if (sr->nested_declarations) {
                if (nesting) resolved = *nesting;
                else if (scope_declarations) resolved.push_back(":where(:scope)");
                for (const auto& text : resolved) {
                    CompiledSelector selector;
                    SelectorParseError error;
                    if (!parse_selector(text, &selector, &error)) { valid = false; break; }
                    selectors.push_back(std::move(selector));
                }
            } else {
                for (const auto& text : sr->selectors) {
                    CompiledSelector selector;
                    std::string expanded;
                    if (!parse_scoped_selector(text, !compiling_scopes_.empty(), &selector, nesting, &expanded)) {
                        valid = false;
                        break;
                    }
                    resolved.push_back(std::move(expanded));
                    selectors.push_back(std::move(selector));
                }
            }
            // An invalid selector list discards its children too. Compiling
            // them independently would leak styles outside the parent rule.
            if (!valid || selectors.empty()) continue;
            compile_declarations(*sr, sr->declarations, std::move(selectors), origin, source_index, layer_ordinal);
            compile_rules(sr->nested_rules, origin, source_index, layer_ordinal, &resolved);
        } else {
            const auto* ar = static_cast<const GenericAtRule*>(r.get());
            // Only grouping rules may be nested inside a style rule.
            if (nesting && ar->name != "media" && ar->name != "supports" && ar->name != "layer" &&
                ar->name != "container" && ar->name != "scope") continue;
            // Conditional at-rules gate their body. A false condition
            // contributes no rules at all, rather than contributing rules that
            // silently apply.
            if (ar->name == "media") {
                if (!evaluate_media_query(ar->prelude, media_)) continue;
            } else if (ar->name == "scope") {
                class_change_unbounded_ = true;
                // `(<root list>)? [to (<limit list>)]?`: both lists optional.
                auto spec = std::make_shared<ScopeSpec>();
                if (!ar->has_block || !parse_scope_prelude(ar->prelude, !compiling_scopes_.empty(),
                                                          &spec->roots, &spec->limits, nesting)) continue;
                spec->implicit_root = compiling_scope_root_;
                if (spec->roots.empty() && spec->implicit_root) cache_unsafe_scope_ = true;
                const auto classify_boundary = [&](const CompiledSelector& selector) {
                    bool has = false, positional = false, sibling = false;
                    classify_selector(selector.sequence, &sibling,
                                      &has, &positional, &hover_reach_, &active_reach_, &focus_within_reach_, false);
                    cache_unsafe_sibling_composition_ = cache_unsafe_sibling_composition_ || sibling;
                    if (sibling) sibling_subject_reach_.everything = true;
                    if (sibling) sibling_context_class_keyed_ = false;
                    uses_empty_ = uses_empty_ || sequence_uses_empty(selector.sequence);
                    counts_from_the_end_ = counts_from_the_end_ || counts_from_the_end(selector.sequence);
                    mutation_dependencies(selector.sequence, false, &has_hover_dependency_,
                                          &has_active_dependency_, &style_attribute_selectors_, &selector_inputs_);
                    if (sibling)
                        mutation_dependencies(selector.sequence, true, &sibling_hover_dependency_,
                                              &sibling_active_dependency_, &style_attribute_selectors_);
                    // The subject key folds its own rank, not every ancestor's.
                    cache_unsafe_scope_ = cache_unsafe_scope_ || positional;
                    cache_unsafe_has_ = cache_unsafe_has_ || has;
                    if (has) has_subject_reach_.everything = true;
                    shape_key_folds_range_ = shape_key_folds_range_ || uses_range(selector.sequence);
                    shape_key_folds_validity_ = shape_key_folds_validity_ || uses_validity(selector.sequence);
                    shape_key_folds_default_ = shape_key_folds_default_ || uses_default(selector.sequence);
                };
                for (const auto& root : spec->roots) classify_boundary(root);
                for (const auto& limit : spec->limits) classify_boundary(limit);
                compiling_scopes_.push_back(std::move(spec));
                compile_group(*ar, origin, source_index, layer_ordinal, nullptr);
                compiling_scopes_.pop_back();
                continue;
            } else if (ar->name == "supports") {
                if (!evaluate_supports(ar->prelude)) continue;
            } else if (ar->name == "font-face") {
                // Descriptors only; the block never contributes style rules.
                if (ar->has_block && origin != DeclarationOrigin::UserAgent) {
                    FontFace face;
                    for (const Declaration& d : ar->declarations) {
                        std::string resolved = d.value_text;
                        resolve_stylesheet_value_urls(&resolved, ar->source_url);
                        const std::string_view value = descriptor_trim(resolved);
                        if (d.property == "font-family") {
                            if (face.family.empty()) face.family = std::string(unquote_family(value));
                        } else if (d.property == "src") {
                            auto sources = font_sources(value);
                            if (!sources.empty()) {
                                face.sources = std::move(sources);
                                face.src.clear();
                                for (const auto& source : face.sources) {
                                    if (source.compare(0, 4, "url:") == 0) { face.src = source.substr(4); break; }
                                }
                            }
                        } else if (d.property == "font-weight") {
                            if (face.weight.empty()) face.weight = std::string(value);
                        } else if (d.property == "font-style") {
                            if (face.style.empty()) face.style = std::string(value);
                        }
                    }
                    // A rule with only local() sources is still a rule: the host
                    // may have that font installed.
                    if (!face.family.empty() && !face.sources.empty()) {
                        const bool seen = std::any_of(font_faces_.begin(), font_faces_.end(), [&](const FontFace& f) {
                            return f.family == face.family && f.src == face.src &&
                                   f.weight == face.weight && f.style == face.style &&
                                   f.sources == face.sources;
                        });
                        if (!seen) font_faces_.push_back(std::move(face));
                    }
                }
                continue;
            } else if (ar->name == "keyframes") {
                KeyframeAnimation animation;
                if (parse_keyframes_rule(*ar, &animation)) {
                    const auto priority = std::make_pair(static_cast<int>(origin), layer_ordinal);
                    const auto prior = keyframe_priorities_.find(animation.name);
                    if (prior == keyframe_priorities_.end() || priority.first > prior->second.first ||
                        (priority.first == prior->second.first &&
                         layer_path(priority.second) >= layer_path(prior->second.second))) {
                        keyframe_priorities_[animation.name] = priority;
                        keyframes_[animation.name] = std::move(animation);
                    }
                }
                continue;
            } else if (ar->name == "property") {
                // CSS Properties & Values L1. An invalid rule contributes no
                // descriptor and is otherwise inert, so it is dropped here
                // rather than at parse time.
                if (auto d = parse_at_property_rule(*ar)) property_registry_.register_descriptor(*d);
                continue;
            } else if (ar->name == "layer") {
                // CSS Cascade 5 §6.4.4. Two forms. The statement form,
                // `@layer a, b, c;`, only fixes the ORDER — which is the whole
                // point of writing it, since a layer's priority comes from
                // where it was first named, not from where its rules sit. The
                // block form assigns its rules to one layer.
                //
                // Doing neither, which is what happened before, left every
                // layered rule at kUnlayeredOrdinal — i.e. unlayered — so it
                // competed on specificity alone and a layered `.layered-btn`
                // beat the unlayered `button` rule it was written to lose to.
                // menu.html's button then took `padding: 4px 8px` instead of
                // `8px 20px`, which was enough for its label to stop wrapping
                // and its card to come out 108.57 against Chrome's 113.
                if (!ar->has_block) {
                    size_t start = 0;
                    while (start <= ar->prelude.size()) {
                        const size_t comma = ar->prelude.find(',', start);
                        const std::string_view piece =
                            std::string_view(ar->prelude).substr(
                                start, comma == std::string::npos ? std::string::npos
                                                                  : comma - start);
                        std::string full = layer_prefix_;
                        if (!full.empty()) full += '.';
                        full.append(trim_ascii(piece));
                        layer_ordinal_for(full);
                        if (comma == std::string::npos) break;
                        start = comma + 1;
                    }
                    continue;
                }
                const std::string_view raw_name = trim_ascii(ar->prelude);
                // An anonymous `@layer { ... }` is its own layer that nothing
                // else can name or reopen, so give it a name no author can
                // write.
                std::string full = layer_prefix_;
                if (!full.empty()) full += '.';
                if (raw_name.empty()) {
                    full += "%anon" + std::to_string(layer_names_.size());
                } else {
                    full.append(raw_name);
                }
                const int ordinal = layer_ordinal_for(full);
                const std::string saved_prefix = layer_prefix_;
                layer_prefix_ = full;
                compile_group(*ar, origin, source_index, ordinal, nesting);
                layer_prefix_ = saved_prefix;
                continue;
            } else if (ar->name == "container") {
                auto condition = trim_ascii(ar->prelude);
                CompiledContainerQuery query;
                const auto space = condition.find_first_of(" \t\r\n\f");
                const auto paren = condition.find('(');
                if (space != std::string_view::npos && space < paren &&
                    !iequals_ascii(condition.substr(0,space), "not")) {
                    query.name = condition.substr(0,space);
                    condition = trim_ascii(condition.substr(space));
                }
                if (!query.condition.parse(condition)) continue;
                const size_t index = container_queries_.size();
                container_queries_.push_back(std::move(query));
                compiling_containers_.push_back(index);
                compile_group(*ar, origin, source_index, layer_ordinal, nesting);
                compiling_containers_.pop_back();
                continue;
            } else {
                // Only recognized grouping rules may contribute style rules.
                // Unknown blocks are ignored as a unit (CSS Syntax 3), while
                // descriptors/keyframes are consumed by their own subsystems.
                // Recursing here leaked nested selectors into the global cascade.
                if (origin != DeclarationOrigin::UserAgent && ar->name != "keyframes" &&
                    ar->name != "charset" &&
                    std::find(unsupported_at_rules_.begin(), unsupported_at_rules_.end(), ar->name) == unsupported_at_rules_.end()) {
                    unsupported_at_rules_.push_back(ar->name);
                }
                continue;
            }
            compile_group(*ar, origin, source_index, layer_ordinal, nesting);
        }
    }
}

void CascadeEngine::add_stylesheet(const Stylesheet* sheet, DeclarationOrigin origin) {
    if (!sheet) return;
    ++container_generation_;
    compiling_scope_root_ = sheet->scope_root;
    compile_rules(sheet->rules, origin, &next_source_index_, kUnlayeredOrdinal);
    compiling_scope_root_ = nullptr;
    rank_layers();
    // Cached match lists were computed against the previous rule set. Without
    // this, a sheet added after the first compute() applies only to elements
    // that miss the cache — which looks like a selector bug, not a staleness
    // bug, and is exactly how it first showed up here.
    shape_cache_.clear();
}

bool CascadeEngine::container_matches(const CompiledRule& rule, const Element& element) const {
    for (size_t query : rule.container_conditions) {
        if (!container_provider_ || !container_provider_->matches(element,query)) return false;
    }
    return true;
}

bool CascadeEngine::rule_matches(const CompiledRule& rule, const Element& e,
                                 const ElementStateProvider& state, bool pseudo, int* distance) const {
    *distance = kUnscopedDistance;
    const auto body_matches = [&](const Element* root) {
        return pseudo ? selector_matches_sequence_ignoring_pseudo(rule.selector.sequence, e, state, root)
                      : selector_matches(rule.selector, e, state, root);
    };
    if (rule.scopes.empty()) return body_matches(nullptr);
    std::vector<const Element*> ancestors;
    for (const Element* a = &e; a; a = parent_el(*a)) ancestors.push_back(a);
    // Retain every valid outer instance: the closest one may not admit an
    // inner root, or the body may match only against a farther :scope. Dynamic
    // programming bounds work by tree depth rather than combinations of roots.
    std::vector<bool> previous(ancestors.size()), current(ancestors.size());
    bool nested = false;
    for (const auto& spec : rule.scopes) {
        std::fill(current.begin(), current.end(), false);
        for (size_t i = 0; i < ancestors.size(); ++i) {
            const Element* candidate = ancestors[i];
            const auto root_matches = [&](const Element* outer) {
                if (spec->roots.empty()) {
                    return candidate == (spec->implicit_root ? spec->implicit_root : ancestors.back());
                }
                for (const auto& root : spec->roots)
                    if (selector_matches(root, *candidate, state, outer)) return true;
                return false;
            };
            bool hit = !nested && root_matches(nullptr);
            if (nested) {
                for (size_t outer = i; outer < ancestors.size(); ++outer) {
                    if (previous[outer] && root_matches(ancestors[outer])) { hit = true; break; }
                }
            }
            if (!hit) continue;
            // Root is included; a limit and every descendant below it are not.
            for (size_t between = 0; hit && between < i; ++between) {
                for (const auto& limit : spec->limits) {
                    if (selector_matches(limit, *ancestors[between], state, candidate)) {
                        hit = false;
                        break;
                    }
                }
            }
            current[i] = hit;
        }
        previous.swap(current);
        nested = true;
    }
    for (size_t i = 0; i < ancestors.size(); ++i) {
        if (previous[i] && body_matches(ancestors[i])) {
            *distance = static_cast<int>(i);
            return true;
        }
    }
    return false;
}

const std::vector<MatchedDeclaration>& CascadeEngine::collect_matches(
    const Element& e, const ElementStateProvider& state) const {
    const uint64_t key = try_compute_shape_key(e, state);
    if (key != 0) {
        auto it = shape_cache_.find(key);
        if (it != shape_cache_.end()) {
            ++stats_.hits;
            // By reference. Returning by value here copied the whole match
            // list on every hit, which is most of what the cache was for.
            return it->second;
        }
        ++stats_.misses;
    } else {
        ++stats_.skipped;
    }

    std::vector<MatchedDeclaration>& out = uncached_matches_;
    out.clear();
    candidate_rules_.assign(universal_rules_.begin(), universal_rules_.end());
    const auto append = [&](const auto& index, std::string_view key) {
        const auto found = index.find(key);
        if (found != index.end())
            candidate_rules_.insert(candidate_rules_.end(), found->second.begin(), found->second.end());
    };
    append(id_rules_, e.id());
    append(type_rules_, e.tag_name());
    for (const auto name : e.class_list()) append(class_rules_, name);
    // Duplicate class tokens must not apply a rule twice. Source order also
    // preserves the old stable ordering when cascade keys compare equal.
    std::sort(candidate_rules_.begin(), candidate_rules_.end());
    candidate_rules_.erase(std::unique(candidate_rules_.begin(), candidate_rules_.end()), candidate_rules_.end());
    for (const size_t index : candidate_rules_) {
        const CompiledRule& cr = rules_[index];
        if (!container_matches(cr,e)) continue;
        int scope_distance;
        if (!rule_matches(cr, e, state, false, &scope_distance)) continue;
        const Specificity spec = cr.selector.specificity();
        int in_rule = 0;
        for (const Declaration& d : cr.declarations) {
            MatchedDeclaration m;
            m.declaration = &d;
            m.property_id = CssPropertyRegistry::instance().id_of(d.property);
            m.source_url = &cr.rule->source_url;
            m.origin = cr.origin;
            m.specificity = spec;
            m.source_index = cr.source_index;
            m.scope_distance = scope_distance;
            m.in_rule_index = in_rule++;
            m.layer_ordinal = layer_rank(cr.layer_ordinal);
            m.selector_text = cr.selector.source_text;
            out.push_back(std::move(m));
        }
    }

    // Inline styles are deliberately NOT collected here: a MatchedDeclaration
    // borrows its Declaration, and inline declarations are parsed on the fly,
    // so their storage would not outlive this call. compute() applies them
    // directly instead.
    std::stable_sort(out.begin(), out.end(),
                     [](const MatchedDeclaration& a, const MatchedDeclaration& b) {
                         return compare_for_cascade(a, b) < 0;
                     });
    if (key == 0) return out;
    // A selector can read an attribute a script writes a new number into every
    // frame, so entries for shapes that no longer exist have to go sometime.
    // Well above the shapes one page has; nothing holds a list across calls.
    constexpr size_t kMaxCachedMatchLists = 8192;
    if (shape_cache_.size() >= kMaxCachedMatchLists) shape_cache_.clear();
    // Moved in, not copied: the caller reads it through the map either way.
    return shape_cache_.emplace(key, std::move(out)).first->second;
}

namespace {
// CSS Color Adjustment 1 §3 -- the scheme light-dark() picks by on this
// element: its own (inherited) `color-scheme` when that names one scheme or
// says `only`, otherwise the host's preference from the media context.
bool light_dark_is_dark(const ComputedStyle& style, const MediaContext& media) {
    static const int id = CssPropertyRegistry::instance().id_of("color-scheme");
    const std::string_view raw = style.get(id);
    const bool host_dark = media.color_scheme == ColorScheme::Dark;
    if (raw.empty()) return host_dark;
    std::string lower;
    lower.reserve(raw.size());
    for (char c : raw) lower.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    if (lower == "normal") return host_dark;
    const bool only = lower.find("only") != std::string::npos;
    const bool dark = lower.find("dark") != std::string::npos;
    const bool light = lower.find("light") != std::string::npos;
    if (only || (dark != light)) return dark;
    return host_dark;
}

// Rewrites every declaration holding a light-dark() call to the branch the
// effective scheme picks. Runs AFTER var() substitution so a call that
// arrived through a custom property is seen, and before the CSS-wide keyword
// pass so an `inherit` reads the picked branch.
void substitute_light_dark(ComputedStyle* out, std::vector<int>* ids, const MediaContext& media) {
    out->copy_set_ids(*ids);
    bool decided = false, dark = false;
    std::vector<std::pair<int, std::string>> rewrites;
    for (int id : *ids) {
        const std::string_view raw = out->get(id);
        if (raw.find("light-dark(") == std::string_view::npos &&
            raw.find("LIGHT-DARK(") == std::string_view::npos &&
            raw.find("Light-Dark(") == std::string_view::npos) {
            continue;
        }
        if (!decided) { dark = light_dark_is_dark(*out, media); decided = true; }
        std::string resolved;
        if (resolve_light_dark(raw, dark, &resolved)) rewrites.emplace_back(id, std::move(resolved));
    }
    for (auto& r : rewrites) out->set(r.first, r.second);
    expand_substituted_shorthands(rewrites, out);
}
} // namespace

const std::vector<Declaration>& CascadeEngine::inline_declarations(std::string_view text,
        std::vector<Declaration>* scratch) const {
    const auto found = inline_declarations_.find(text);
    if (found != inline_declarations_.end()) return found->second;
    std::vector<Declaration> parsed;
    CssParseError error;
    if (parse_inline_declarations(text, false, &parsed, &error))
        *scratch = expand_declarations(parsed);
    // Bound retained syntax payload and avoid caching large one-off strings.
    size_t bytes = text.size() + scratch->capacity() * sizeof(Declaration);
    for (const auto& declaration : *scratch)
        bytes += declaration.property.capacity() + declaration.value_text.capacity();
    constexpr size_t budget = 64 * 1024;
    if (text.size() > 4096 || bytes > budget) return *scratch;
    if (inline_declarations_.size() >= 128 || inline_declaration_bytes_ + bytes > budget) {
        inline_declarations_.clear();
        inline_declaration_bytes_ = 0;
    }
    inline_declaration_bytes_ += bytes;
    return inline_declarations_.emplace(std::string(text), std::move(*scratch)).first->second;
}

void CascadeEngine::compute(const Element& e, const ElementStateProvider& state,
                            const ComputedStyle* parent, ComputedStyle* out) const {
    // Counted always: a host's stats window reads these. Only the timings wait
    // for WEVA_CASCADE_LOG.
    ++work_profile_.elements;
    CascadePhaseProfile profile(work_profile_, 6);
    // No subsequent operation collects matches again or mutates their storage.
    // Borrow the cached/uncached list through application and keyword rollback.
    const auto& matches = collect_matches(e, state);
    profile.lap(0);
    std::vector<Declaration> inline_scratch;
    apply_declarations(e, matches,
                       e.has_attribute("style") ? inline_declarations(e.get_attribute("style"), &inline_scratch)
                                                : inline_scratch,
                       parent, profile, out);
    resolve_standard_keywords(out, parent, matches, cascade_generation_);
    // Top-layer positioning is a computed-value adjustment after the cascade.
    if (e.is_modal() || e.is_popover_open()) {
        const auto position = out->get("position");
        if (position != "absolute" && position != "fixed") out->set("position", "absolute");
        if (out->get("display") == "contents") out->set("display", "block");
    }
}

void CascadeEngine::apply_declarations(const Element& e, const std::vector<MatchedDeclaration>& matches,
                                       const std::vector<Declaration>& inline_expanded,
                                       const ComputedStyle* parent, CascadePhaseProfile& profile,
                                       ComputedStyle* out) const {
    out->clear();
    auto& reg = CssPropertyRegistry::instance();
    static const int content_id = reg.id_of("content");

    // 1. Declarations from stylesheets, in cascade order — later wins.
    //
    // `winner` records, per property id, the cascade key of whichever
    // declaration currently owns the slot. Only the logical-property aliasing
    // in step 3 needs it: a logical alias has to be compared against the
    // physical winner rather than assumed to lose, so the key must survive the
    // stamping loop that would otherwise discard it.
    const uint64_t gen = ++cascade_generation_;
    winner_keys_.resize(static_cast<size_t>(reg.count()));
    // Custom properties first, in cascade order among themselves, so that a
    // shorthand carrying var() can be expanded AT ITS CASCADE POSITION in the
    // pass below. Expanding it after the cascade instead — the only option
    // when the value cannot be read — let `.row { border-bottom: 1px solid
    // var(--edge) }` overwrite a later `.row:last-child { border-bottom: none }`.
    for (const MatchedDeclaration& m : matches) {
        const std::string& name = m.declaration->property;
        if (CssPropertyRegistry::is_custom_property(name)) {
            out->set(name, m.declaration->value_text);
        }
    }
    // Inline custom properties must be in place before the early shorthand
    // substitution below: `.map { background: var(--bg, #d8e6ef) }` on an
    // element with `style="--bg:#cfe0c6"` resolved against the sheet alone
    // and took the fallback — level-select's discs and roads all grey. Step 2
    // applies the rest of the attribute.
    const auto overruled = [&](const Declaration& d) {
        if (d.important) return false;
        // Important declarations are sorted to the end of the matches.
        for (auto m = matches.rbegin(); m != matches.rend() && m->declaration->important; ++m)
            if (m->declaration->property == d.property) return true;
        for (const Declaration& other : inline_expanded)
            if (other.important && other.property == d.property) return true;
        return false;
    };
    for (const Declaration& d : inline_expanded) {
        if (CssPropertyRegistry::is_custom_property(d.property) && !overruled(d)) {
            out->set(d.property, d.value_text);
        }
    }
    // Inherited custom properties live on the parent; the link is normally
    // attached only for the substitution step, so it is borrowed here for the
    // duration of this pass and released again.
    out->set_inherit_parent(parent);
    std::vector<ShorthandLonghand> early_longhands;
    for (const MatchedDeclaration& m : matches) {
        const std::string& name = m.declaration->property;
        if (CssPropertyRegistry::is_custom_property(name)) continue;
        const int id = m.property_id != kCustomPropertyId ? m.property_id : reg.id_of(name);
        const std::string& value = m.declaration->value_text;
        if (contains_substitution(value) && is_shorthand(name)) {
            std::string resolved;
            if (resolve_env(resolve_attr(value, e), env_, &resolved) &&
                resolve_variables(std::string(resolved), *out, &resolved)) {
                if (m.source_url) resolve_stylesheet_value_urls(&resolved, *m.source_url);
                early_longhands.clear();
                if (expand_shorthand(name, resolved, &early_longhands) && !early_longhands.empty()) {
                    // The shorthand slot keeps the substituted text as well:
                    // readers of the raw shorthand (and tests of it) still see
                    // the resolved value there.
                    if (id != kCustomPropertyId) out->set(id, resolved);
                    else out->set(name, resolved);
                    for (const ShorthandLonghand& lh : early_longhands) {
                        const int lid = reg.id_of(lh.property);
                        if (lid != kCustomPropertyId) out->set(lid, lh.value);
                        else out->set(lh.property, lh.value);
                        if (lid != kCustomPropertyId) {
                            out->set_important(lid, m.declaration->important);
                            winner_keys_[static_cast<size_t>(lid)] = CascadeKey::of(m, gen);
                        }
                    }
                    continue;
                }
            }
        }
        if (id != kCustomPropertyId) out->set(id, value);
        else out->set(name, value);
        if (id != kCustomPropertyId) {
            out->set_important(id, m.declaration->important);
            winner_keys_[static_cast<size_t>(id)] = CascadeKey::of(m, gen);
        }
    }
    out->set_inherit_parent(nullptr);

    // 2. Inline styles.
    {
        {
            // Shorthands in an inline style need expanding just as much as
            // those in a rule. Stylesheet rules are expanded once at compile
            // time (see expand_declarations), and inline styles were reaching
            // the cascade unexpanded — so `style="margin: 0"` set a `margin`
            // slot nothing reads, while the UA sheet's expanded
            // `p { margin: 1em 0 }` longhands kept the element. The oracle
            // found it as a 16px offset on every `<p style="margin:0">`.
            //
            // Expanded per element rather than per rule, which is the cost of
            // an inline style; the early-out inside makes it free when the
            // attribute holds no shorthand.
            const std::vector<Declaration>& expanded = inline_expanded;
            int in_rule = 0;
            for (const Declaration& d : expanded) {
                int id = reg.id_of(d.property);
                const int idx = in_rule++;
                if (CssPropertyRegistry::is_custom_property(d.property)) continue;
                // An inline normal declaration loses to an existing !important
                // one; an inline !important beats a normal one.
                if (id != kCustomPropertyId && out->is_important(id) && !d.important) continue;
                if (id != kCustomPropertyId) out->set(id, d.value_text);
                else out->set(d.property, d.value_text);
                if (id != kCustomPropertyId) {
                    out->set_important(id, d.important);
                    CascadeKey k;
                    k.origin = DeclarationOrigin::Author;
                    k.source_index = static_cast<int>(rules_.size());
                    k.is_inline = true;
                    k.in_rule_index = idx;
                    k.important = d.important;
                    k.generation = gen;
                    winner_keys_[static_cast<size_t>(id)] = k;
                }
            }
        }
    }

    profile.lap(2);
    // 3. Link the inherit chain, then map logical properties onto physical
    // ones, then resolve attr(), env() and var().
    //
    // The link must come FIRST: var() reads custom properties through it, so
    // `color: var(--ink)` sees an ancestor's --ink without this style having
    // to copy every ancestor custom property into itself.
    out->set_inherit_parent(parent);

    // Logical properties are mapped BEFORE substitution, so `margin-inline-start:
    // var(--gap)` becomes `margin-left: var(--gap)` and is resolved once, as the
    // physical property it will be laid out as. The mapping itself reads
    // `direction` and `writing-mode` through the inherit chain, which is why the
    // parent link has to be in place first.
    apply_logical_properties(out, winner_keys_.data(), reg.count(), gen);

    // Custom properties are resolved in their own pass first — CSS-wide
    // keywords, `@property` syntax validation and initial-value seeding —
    // matching the C#, so a `var()` reference below reads a settled value.
    // attr() in one is read here, off the element that declares it.
    resolve_custom_properties(e, out, parent);
    profile.lap(3);

    // attr() and env() run BEFORE var().
    {
        std::vector<std::pair<int, std::string>> rewrites;
        std::vector<int> env_drops;
        out->copy_set_ids(property_ids_);
        for (int id : property_ids_) {
            const std::string_view value = out->get(id);
            const bool has_attr = value.find("attr(") != std::string_view::npos ||
                                  value.find("ATTR(") != std::string_view::npos;
            const bool has_env = value.find("env(") != std::string_view::npos ||
                                 value.find("ENV(") != std::string_view::npos;
            if (!has_attr && !has_env) continue;
            std::string raw(value);
            bool changed = false;
            if (has_attr) {
                raw = resolve_attr(raw, e, id == content_id);
                changed = true;
            }
            if (raw.find("env(") != std::string::npos || raw.find("ENV(") != std::string::npos) {
                std::string resolved;
                if (!resolve_env(raw, env_, &resolved)) { env_drops.push_back(id); continue; }
                raw = std::move(resolved);
                changed = true;
            }
            if (changed) {
                const auto& winner = winner_keys_[static_cast<size_t>(id)];
                if (!contains_substitution(raw) && winner.generation == gen && winner.source_url)
                    resolve_stylesheet_value_urls(&raw, *winner.source_url);
                rewrites.emplace_back(id, std::move(raw));
            }
        }
        for (auto& r : rewrites) out->set(r.first, r.second);
        expand_substituted_shorthands(rewrites, out);
        // An env() with no usable fallback taints its declaration, same as var().
        for (int id : env_drops) out->unset(id);
    }
    profile.lap(4);
    {
        std::vector<std::pair<int, std::string>> rewrites;
        std::vector<int> drops;
        out->copy_set_ids(property_ids_);
        for (int id : property_ids_) {
            std::string_view raw = out->get(id);
            if (raw.find("var(") == std::string_view::npos &&
                raw.find("VAR(") == std::string_view::npos) {
                continue;
            }
            std::string resolved;
            if (resolve_variables(raw, *out, &resolved)) {
                const auto& winner = winner_keys_[static_cast<size_t>(id)];
                if (winner.generation == gen && winner.source_url)
                    resolve_stylesheet_value_urls(&resolved, *winner.source_url);
                rewrites.emplace_back(id, std::move(resolved));
            } else {
                // §3: invalid at computed-value time. The declaration is
                // dropped so the property falls back to its inherited or
                // initial value in step 4 — NOT left as the literal text.
                drops.push_back(id);
            }
        }
        for (auto& r : rewrites) out->set(r.first, r.second);
        expand_substituted_shorthands(rewrites, out);
        for (int id : drops) out->set(id, "");
        // A dropped declaration must not keep its slot, or step 4 would see it
        // as "already set" and skip the inherit/initial fill.
        for (int id : drops) out->set_important(id, false);
        dropped_ = drops;
    }
    substitute_light_dark(out, &property_ids_, media_);

    // 4. Inheritance and initial values are resolved LAZILY on read — see
    // ComputedStyle::set_inherit_parent. Materialising all 334 registered
    // initial values here measured at 342 ms for 1004 elements, which was the
    // whole cascade runtime; the table is immutable and shared, so an unset
    // slot can defer to it instead of copying a string per element per
    // property.
    //
    // A declaration dropped as invalid-at-computed-value-time must lose its
    // slot entirely, or the lazy read would return the empty string it was
    // stamped with rather than falling through to inherited/initial.
    for (int id : dropped_) out->unset(id);
    dropped_.clear();

    profile.lap(5);
}

// CSS-wide keywords, LAST — after substitution, so `inherit` yields the
// parent's already-substituted computed value rather than the text
// `var(--x)`. `revert`/`revert-layer` first roll back to the appropriate
// lower-priority match. Font-size and line-height retain their inheritance
// source when no rollback target exists.
void CascadeEngine::resolve_standard_keywords(ComputedStyle* out, const ComputedStyle* parent,
                                               const std::vector<MatchedDeclaration>& matches,
                                               uint64_t gen) const {
    const auto& reg = CssPropertyRegistry::instance();
    static const int font_id = reg.id_of("font-size");
    static const int line_id = reg.id_of("line-height");
    bool font_inherited = false;
    bool line_inherited = false;
    std::vector<std::pair<int, std::string>> rewrites;
    out->copy_set_ids(property_ids_);
    for (int id : property_ids_) {
        const std::string_view raw = out->get(id);
        if (!is_css_wide_keyword(trim_ws(raw))) continue;
        const std::string_view name = reg.name_of(id);
        std::string pre(raw);
        if (winner_keys_[static_cast<size_t>(id)].generation == gen) {
            pre = pre_resolve_rollback(name, raw, matches,
                                       winner_keys_[static_cast<size_t>(id)]);
        }
        if (!reg.is_inherited(id) && iequals_ascii(trim_ws(pre), "inherit"))
            out->set_inherits_non_inherited(true);
        if (id == font_id || id == line_id) {
            const auto keyword = trim_ws(pre);
            // Relative syntax copied from the parent is not a new
            // declaration relative to that parent. Preserve its source
            // so layout inherits the parent's computed pixel size.
            const bool inherited = iequals_ascii(keyword, "inherit") ||
                iequals_ascii(keyword, "unset") || iequals_ascii(keyword, "revert") ||
                iequals_ascii(keyword, "revert-layer");
            if (id == font_id) font_inherited = inherited;
            else {
                line_inherited = inherited;
                // A rollback with no remaining declaration defaults to
                // inheritance for this inherited property, not normal.
                if (inherited) pre = "inherit";
            }
        }
        std::string resolved;
        if (resolve_css_wide_keyword(id, pre, parent, &resolved)) {
            rewrites.emplace_back(id, std::move(resolved));
        } else {
            rewrites.emplace_back(id, std::move(pre));
        }
    }
    for (auto& r : rewrites) out->set(r.first, r.second);
    if (font_inherited) out->mark_font_size_inherited();
    if (line_inherited) out->mark_line_height_inherited();
}

void CascadeEngine::resolve_custom_properties(const Element& e, ComputedStyle* out,
                                              const ComputedStyle* parent) const {
    // Pass 1 — CSS-wide keywords and `@property` syntax validation on the
    // custom properties authored on THIS element. Runs before substitution, so
    // a `var()` reference elsewhere reads the resolved value.
    //
    // The names are snapshotted because the loop writes back into the same map.
    std::vector<std::string> names;
    names.reserve(out->custom_properties().size());
    for (const auto& kv : out->custom_properties()) names.push_back(kv.first);

    for (const std::string& name : names) {
        std::string value(out->get(name));
        if (value.find("attr(") != std::string::npos || value.find("ATTR(") != std::string::npos) {
            value = resolve_attr(value, e, true);
            out->set(name, value);
        }
        std::string resolved;

        // CSS Cascade L5 §7.3: `unset` is `inherit` for an inherited property
        // and `initial` otherwise. Every custom property looks inherited to a
        // keyword resolver, so only the registry can tell that a property
        // declared `inherits: false` takes the `initial` branch — which is why
        // this intercept sits ahead of the resolver rather than inside it.
        if (property_registry_.is_non_inheriting(name) &&
            is_css_wide_keyword(trim_ws(value)) && iequals_ascii(trim_ws(value), "unset")) {
            resolved = *property_registry_.initial_value(name);
        } else if (!resolve_css_wide_keyword_custom(name, value, parent, &resolved)) {
            resolved = value;
        }

        // A value violating the declared syntax is invalid at computed-value
        // time and falls back to the descriptor's initial value. Unregistered
        // properties have no syntax to violate.
        if (!property_registry_.validate_value(name, resolved)) {
            if (const std::string* init = property_registry_.initial_value(name)) {
                out->set(name, *init);
            }
        } else if (resolved != value) {
            out->set(name, resolved);
        }
    }

    // Pass 2 — seed the initial value of every registered property this element
    // does not declare. A non-inheriting one always takes it; an inheriting one
    // only when no ancestor supplies it, which is the root case.
    //
    // Seeding is also what makes `inherits: false` work at all here: this port
    // reads inherited custom properties lazily through the parent chain, and a
    // value stamped locally is what stops that walk.
    if (property_registry_.count() == 0) return;
    for (const auto& kv : property_registry_.all()) {
        const PropertyDescriptor& d = kv.second;
        if (out->contains_own(d.name)) continue;
        if (!d.inherits || !out->contains(d.name)) out->set(d.name, d.initial_value);
    }
}

bool CascadeEngine::compute_pseudo_element(const Element& host, std::string_view pseudo_name,
                                           const ElementStateProvider& state,
                                           const ComputedStyle& host_style,
                                           ComputedStyle* out) const {
    ++work_profile_.pseudos;
    CascadePhaseProfile profile(work_profile_, 7);
    auto it = pseudo_rules_.find(std::string(pseudo_name));
    if (it == pseudo_rules_.end() || it->second.empty()) return false;

    // Match on the ORIGINATING element, ignoring the pseudo-element marker on
    // the rightmost compound — selector_matches deliberately refuses those, so
    // the sequence is matched directly here.
    std::vector<MatchedDeclaration> matches;
    for (const CompiledRule& cr : it->second) {
        if (!container_matches(cr,host)) continue;
        int scope_distance;
        if (!rule_matches(cr, host, state, true, &scope_distance)) continue;
        const Specificity spec = cr.selector.specificity();
        int in_rule = 0;
        for (const Declaration& d : cr.declarations) {
            MatchedDeclaration m;
            m.declaration = &d;
            m.property_id = CssPropertyRegistry::instance().id_of(d.property);
            m.source_url = &cr.rule->source_url;
            m.origin = cr.origin;
            m.specificity = spec;
            m.source_index = cr.source_index;
            m.scope_distance = scope_distance;
            m.in_rule_index = in_rule++;
            m.layer_ordinal = layer_rank(cr.layer_ordinal);
            m.selector_text = cr.selector.source_text;
            matches.push_back(std::move(m));
        }
    }
    // No matching rule means the author wrote no such pseudo for this host.
    // That is "no box", not "an empty box" — hence false rather than an empty
    // ComputedStyle.
    if (matches.empty()) return false;

    std::stable_sort(matches.begin(), matches.end(),
                     [](const MatchedDeclaration& a, const MatchedDeclaration& b) {
                         return compare_for_cascade(a, b) < 0;
                     });

    profile.lap(1);

    // The host is the inheritance source, not the host's parent, and it is
    // what attr() reads.
    apply_declarations(host, matches, {}, &host_style, profile, out);
    resolve_standard_keywords(out, &host_style, matches, cascade_generation_);
    return true;
}

KeyframeAnimation CascadeEngine::resolve_keyframes(const KeyframeAnimation& animation, const Element& e,
                                                   const ComputedStyle& style) const {
    const auto& reg = CssPropertyRegistry::instance();
    CascadePhaseProfile profile(work_profile_, 6);
    // Each frame is cascaded as if below `style`, which is how var() and
    // `direction` read the element's own values. A registered property that
    // does not inherit has to be handed down.
    std::vector<Declaration> own;
    for (const auto& entry : property_registry_.all()) {
        if (entry.second.inherits) continue;
        own.emplace_back();
        own.back().property = entry.first;
        own.back().value_text = std::string(style.get(entry.first));
    }
    KeyframeAnimation resolved = animation;
    ComputedStyle computed;
    std::vector<MatchedDeclaration> matches;
    for (Keyframe& frame : resolved.frames) {
        matches.clear();
        for (const std::vector<Declaration>* list : {&own, &frame.declarations}) {
            for (const Declaration& d : *list) {
                MatchedDeclaration m;
                m.declaration = &d;
                m.property_id = reg.id_of(d.property);
                m.source_url = &frame.source_url;
                m.in_rule_index = static_cast<int>(matches.size());
                matches.push_back(m);
            }
        }
        apply_declarations(e, matches, {}, &style, profile, &computed);
        // A value whose var() has nothing behind it is `unset`, and the
        // keywords mean the element's real parent.
        for (const MatchedDeclaration& m : matches)
            if (m.property_id != kCustomPropertyId && !computed.contains(m.property_id)) computed.set(m.property_id, "unset");
        resolve_standard_keywords(&computed, style.inherit_parent(), matches, cascade_generation_);
        frame.values.clear();
        for (int id : computed.set_ids())
            if (!is_logical_property(id) && !is_shorthand(reg.name_of(id)))
                frame.values.push_back({id, std::string(computed.get(id))});
    }
    index_keyframe_properties(&resolved);
    return resolved;
}

void CascadeEngine::report_work_profile() const {
    if (!work_profile_.elements && !work_profile_.pseudos) return;
    static constexpr const char* names[] = {"match", "pseudo match", "declarations", "logical/custom",
                                           "attr/env", "variables", "keywords", "pseudo keywords"};
    std::fprintf(stderr, "    cascade work: %zu elements, %zu pseudo queries\n",
                 work_profile_.elements, work_profile_.pseudos);
    for (size_t i = 0; i < work_profile_.ms.size(); ++i)
        std::fprintf(stderr, "    cascade part: %-14s %.3f ms\n", names[i], work_profile_.ms[i]);
    work_profile_ = {};
}

bool CascadeEngine::resolve_pseudo_content(const ComputedStyle& pseudo_style,
                                           std::string* text) {
    std::string_view raw = pseudo_style.get("content");
    if (raw.empty()) return false;
    // `none` and `normal` both suppress the box.
    if (raw == "none" || raw == "normal") return false;

    CssParseError err;
    CssValuePtr v = parse_css_value(raw, &err);
    if (!v) return false;
    if (v->kind() == CssValueKind::String) {
        *text = static_cast<const CssString&>(*v).text;
        return true;   // `content: ""` still generates a box, with empty text
    }
    // attr(), counter(), url() and image content are not handled in v1; the
    // caller treats false as "no pseudo box" rather than rendering the literal
    // function text.
    return false;
}

namespace {

void append_content_item(const CssValue& v, const Element* host, std::string* out) {
    switch (v.kind()) {
    case CssValueKind::String:
        *out += static_cast<const CssString&>(v).text;
        return;
    case CssValueKind::List:
        for (const CssValuePtr& item : static_cast<const CssValueList&>(v).items) {
            if (item) append_content_item(*item, host, out);
        }
        return;
    case CssValueKind::Keyword:
    case CssValueKind::Identifier: {
        const std::string& name = v.kind() == CssValueKind::Keyword
                                      ? static_cast<const CssKeyword&>(v).name
                                      : static_cast<const CssIdentifier&>(v).name;
        // CSS Generated Content §3.2: the `quotes` initial pair for English.
        if (name == "open-quote") *out += "\xE2\x80\x9C";
        else if (name == "close-quote") *out += "\xE2\x80\x9D";
        return;
    }
    case CssValueKind::FunctionCall: {
        const auto& f = static_cast<const CssFunctionCall&>(v);
        if (f.name == "attr" && host && !f.arguments.empty() && f.arguments[0]) {
            const CssValue& a = *f.arguments[0];
            std::string attr;
            if (a.kind() == CssValueKind::Identifier) attr = static_cast<const CssIdentifier&>(a).name;
            else if (a.kind() == CssValueKind::Keyword) attr = static_cast<const CssKeyword&>(a).name;
            else if (a.kind() == CssValueKind::List) {
                const auto& l = static_cast<const CssValueList&>(a);
                if (!l.items.empty() && l.items[0]) {
                    if (l.items[0]->kind() == CssValueKind::Identifier)
                        attr = static_cast<const CssIdentifier&>(*l.items[0]).name;
                    else if (l.items[0]->kind() == CssValueKind::Keyword)
                        attr = static_cast<const CssKeyword&>(*l.items[0]).name;
                }
            }
            if (!attr.empty()) *out += std::string(host->get_attribute(attr));
        }
        // counter(), counters(), url(), image-set(): a box with no text.
        return;
    }
    default:
        return;
    }
}

} // namespace

bool CascadeEngine::resolve_pseudo_content(const ComputedStyle& pseudo_style, const Element* host,
                                           std::string* text) {
    std::string_view raw = pseudo_style.get("content");
    if (raw.empty() || raw == "none" || raw == "normal") return false;
    CssParseError err;
    CssValuePtr v = parse_css_value(raw, &err);
    if (!v) return false;
    if (v->kind() == CssValueKind::Keyword || v->kind() == CssValueKind::Identifier) {
        const std::string& name = v->kind() == CssValueKind::Keyword
                                      ? static_cast<const CssKeyword&>(*v).name
                                      : static_cast<const CssIdentifier&>(*v).name;
        if (name == "none" || name == "normal" || name == "inherit" || name == "initial" ||
            name == "unset") {
            return false;
        }
    }
    text->clear();
    append_content_item(*v, host, text);
    return true;
}

namespace {

// CSS Fonts 4 §2.1's generic families (and the `ui-*` and `emoji`/`math`/
// `fangsong` ones), plus the CSS-wide keywords: none names a font.
bool is_generic_or_keyword(std::string_view name) {
    static constexpr std::string_view kSkip[] = {
        "serif", "sans-serif", "monospace", "cursive", "fantasy", "system-ui", "ui-serif",
        "ui-sans-serif", "ui-monospace", "ui-rounded", "emoji", "math", "fangsong",
        "inherit", "initial", "unset", "revert", "revert-layer",
    };
    for (std::string_view s : kSkip) if (iequals_ascii(name, s)) return true;
    return false;
}

}   // namespace

void append_font_family_names(std::string_view stack, std::vector<std::string>* out) {
    if (!out) return;
    // Split at top-level commas: a comma inside quotes or parentheses
    // (`var(--a, b)`) is part of the entry.
    size_t start = 0;
    int depth = 0;
    char quote = 0;
    for (size_t i = 0; i <= stack.size(); ++i) {
        const bool end = i == stack.size();
        const char c = end ? ',' : stack[i];
        if (!end && quote) {
            if (c == '\\' && i + 1 < stack.size()) ++i;
            else if (c == quote) quote = 0;
            continue;
        }
        if (!end && (c == '"' || c == '\'')) { quote = c; continue; }
        if (!end && c == '(') { ++depth; continue; }
        if (!end && c == ')') { if (depth > 0) --depth; continue; }
        if (c != ',' || depth != 0) continue;
        std::string_view entry = stack.substr(start, i - start);
        start = i + 1;
        while (!entry.empty() && (entry.front() == ' ' || entry.front() == '\t' || entry.front() == '\n' || entry.front() == '\r')) entry.remove_prefix(1);
        while (!entry.empty() && (entry.back() == ' ' || entry.back() == '\t' || entry.back() == '\n' || entry.back() == '\r')) entry.remove_suffix(1);
        if (entry.size() >= 2 && (entry.front() == '"' || entry.front() == '\'') && entry.back() == entry.front()) {
            entry = entry.substr(1, entry.size() - 2);
        }
        if (entry.empty() || entry.find("var(") != std::string_view::npos || is_generic_or_keyword(entry)) continue;
        bool seen = false;
        for (const std::string& have : *out) if (iequals_ascii(have, entry)) { seen = true; break; }
        if (!seen) out->emplace_back(entry);
    }
}

std::vector<std::string> CascadeEngine::font_family_names() const {
    std::vector<std::string> names;
    for (const CompiledRule& rule : rules_) {
        if (rule.origin != DeclarationOrigin::Author) continue;
        for (const Declaration& d : rule.declarations) {
            if (d.property == "font-family") append_font_family_names(d.value_text, &names);
        }
    }
    return names;
}

} // namespace weva
