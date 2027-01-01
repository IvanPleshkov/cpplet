#include "semantics/declared_units.h"

#include "diagnostics/diagnostics.h"
#include "semantics/declaration.h"
#include "semantics/declaration_identity.h"
#include "semantics/scope.h"
#include "semantics/scope_predicates.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace {

// The functions of one name whose parameters are written alike, and where each unit declares one first.
struct Alike {
    std::uint64_t spelling = 0;
    WrittenDeclaration written;
    std::vector<const Declaration*> functions;
    FunctionUnits at;
};

void mix(std::uint64_t& h, std::uint64_t v) { h = (h ^ v) * 0x9E3779B97F4A7C15ull ^ (h >> 29); }

void spell(const Node* n, std::uint64_t& h) {
    if (!n) return mix(h, 1);
    mix(h, static_cast<std::uint64_t>(n->kind) + 2);
    mix(h, std::hash<std::string_view>{}(n->text));
    mix(h, static_cast<std::uint64_t>(n->keyword_id));
    mix(h, static_cast<std::uint64_t>(n->punct_id));
    mix(h, static_cast<std::uint64_t>(n->int_value));
    mix(h, static_cast<std::uint64_t>(n->type_modifiers));   // `long` is an `int` with one
    mix(h, n->is_pack * 4u + n->is_noexcept * 2u + n->is_volatile_method);
    mix(h, std::hash<std::string_view>{}(n->float_spelling()));
    mix(h, n->children.size());
    for (const auto& c : n->children) spell(c.get(), h);
}

// Without the names and the default arguments of the parameters.
std::uint64_t spelling_of(const WrittenDeclaration& f) {
    std::uint64_t h = 0;
    if (f.head && !f.head->children.empty()) spell(f.head->children[0].get(), h);
    if (const Node* const list = parameter_list_of(*f.node))
        for (const auto& p : list->children) {
            if (!p) continue;
            mix(h, static_cast<std::uint64_t>(p->kind) * 2 + p->is_pack);
            if (p->kind == NodeKind::ParamDecl && !p->children.empty()) spell(p->children[0].get(), h);
        }
    return h;
}

const Node* default_argument(const Node& list, std::size_t i) {
    const Node* const p = list.children[i].get();
    return p && p->kind == NodeKind::ParamDecl && p->children.size() > 2 ? p->children[2].get() : nullptr;
}

// The number that a literal is, `nullptr` as 0.
std::optional<long double> number_of(const Node& n) {
    switch (n.kind) {
        case NodeKind::IntegerLit: return static_cast<long double>(n.int_value);
        case NodeKind::FloatLit: return static_cast<long double>(n.float_value);
        case NodeKind::BoolLit: return n.keyword_id == KeywordId::True ? 1 : 0;
        case NodeKind::NullPtrLit: return 0;
        case NodeKind::ParenExpr: return n.children.size() == 1 && n.children[0] ? number_of(*n.children[0]) : std::nullopt;
        case NodeKind::UnaryOp:
            if (n.punct_id == PunctuatorId::Minus && n.children.size() == 1 && n.children[0])
                if (const auto v = number_of(*n.children[0])) return -*v;
            return std::nullopt;
        default: return std::nullopt;
    }
}

// Two literals of two values. (`3` and `N` may be one.)
bool differ_in_value(const Node& a, const Node& b) {
    if (a.kind == b.kind && (a.kind == NodeKind::StringLit || a.kind == NodeKind::CharLit)) return a.text != b.text;
    const auto x = number_of(a), y = number_of(b);
    return x && y && *x != *y;
}

void check_default_arguments(const Alike& a, SymbolTable& st, Diagnostics& diagnostics) {
    const std::size_t n = parameter_list_of(*a.written.node)->children.size();
    for (std::size_t i = 0; i < n; ++i) {
        const Declaration* first = nullptr;
        const Node* value = nullptr;
        std::uint64_t spelling = 0;
        for (const Declaration* const f : a.functions) {
            const Node* const list = parameter_list_of(*f->ast_node);
            const Node* const written = list->children.size() == n ? default_argument(*list, i) : nullptr;
            if (!written || f->tu_local_index) continue;
            std::uint64_t h = 0;
            spell(written, h);
            if (!first) {
                first = f;
                value = written;
                spelling = h;
            } else if (h != spelling && f->ast_node->tu_index != first->ast_node->tu_index
                       && differ_in_value(*written, *value)
                       && !parameters_certainly_differ({first->ast_node, first->template_decl_node, first->owning_scope},
                                                       {f->ast_node, f->template_decl_node, f->owning_scope}, st)) {
                DiagnosticLocation at;
                at.line = static_cast<std::uint32_t>(list->children[i]->start_loc.line);
                at.column = static_cast<std::uint32_t>(list->children[i]->start_loc.column);
                at.tu_index = f->ast_node->tu_index;
                diagnostics.error(at, "another file gives this parameter of '" + std::string(f->name)
                                          + "' another default argument, which is not supported");
                return;
            }
        }
    }
}

void separate(SymbolTable& st, const std::vector<Declaration*>& bucket, Diagnostics& diagnostics) {
    std::vector<Alike> all;
    bool several_units = false;
    std::uint32_t unit = 0;
    for (const Declaration* d : bucket) {
        if (!d || d->kind != DeclKind::Function || !d->ns_name_tus || !d->ast_node || !d->ast_node->tu_index
            || !parameter_list_of(*d->ast_node)) continue;
        const Node& n = *d->ast_node;
        several_units = several_units || (unit && unit != n.tu_index);
        unit = n.tu_index;
        const WrittenDeclaration written{&n, d->template_decl_node, d->owning_scope};
        const std::uint64_t spelling = spelling_of(written);
        auto group = std::find_if(all.begin(), all.end(), [&](const Alike& a) { return a.spelling == spelling; });
        if (group == all.end()) {
            all.emplace_back();
            group = all.end() - 1;
            group->spelling = spelling;
            group->written = written;
        }
        group->functions.push_back(d);
        const std::uint32_t order = d->first_decl_order ? d->first_decl_order : n.tu_order;
        group->at.add(n.tu_index, order);
        // (The place of a copy that the merge dropped is not known: it counts as in front of everything.)
        if (const auto* const others = st.units_sharing(&n)) {
            several_units = true;
            for (const std::uint32_t other : *others) group->at.add(other, 1);
        }
    }
    if (!several_units) return;
    for (const Alike& a : all) check_default_arguments(a, st, diagnostics);
    if (all.size() < 2) return;
    std::vector<FunctionUnits*> joined;
    for (const Alike& a : all) {
        FunctionUnits* const units = st.new_function_units();
        *units = a.at;
        joined.push_back(units);
    }
    for (std::size_t i = 0; i < all.size(); ++i)
        for (std::size_t k = i + 1; k < all.size(); ++k) {
            if (parameters_certainly_differ(all[i].written, all[k].written, st)) continue;
            const bool one = functions_have_one_signature(all[i].written, all[k].written, st);
            joined[i]->add(all[k].at, one);
            joined[k]->add(all[i].at, one);
        }
    for (std::size_t i = 0; i < all.size(); ++i)
        for (const Declaration* d : all[i].functions) {
            auto* const f = const_cast<Declaration*>(d);
            f->units = joined[i];
            f->ns_name_tus = &joined[i]->declaring;
        }
}

void walk(SymbolTable& st, Scope& s, Diagnostics& diagnostics) {
    if (!scope_pred::is_namespace_like(&s)) return;
    // (The lookups of the comparison may file names.)
    std::vector<std::vector<Declaration*>> buckets;
    for (const Declaration* d : declarations_in_order(s))
        if (const auto* const bucket = s.find_direct(d->name); bucket && bucket->size() > 1 && bucket->front() == d)
            buckets.push_back(*bucket);
    for (const auto& bucket : buckets) separate(st, bucket, diagnostics);
    const std::vector<Scope*> children = s.children;
    for (Scope* c : children)
        if (c) walk(st, *c, diagnostics);
}

}  // namespace

void separate_functions_by_unit(SymbolTable& st, Diagnostics& diagnostics) { walk(st, st.root(), diagnostics); }
