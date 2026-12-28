#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <vector>

using namespace rules;

namespace {

// `: name(args), name(args), …` after a ctor head (NameRef ParenGroup)
// inside ClassBody, or at file/namespace scope for out-of-line ctor
// definitions (where the head's name is a QualifiedName). Each
// `name(args)` becomes a MemInit with the NameRef and an ArgList
// extracted from the parens.
//
// Priority: must precede `func-call` — an init-list entry shares
// shape with a function call and func-call would otherwise swallow
// it, losing the `name + args` split.
class MemInitListRule : public Rule {
public:
    std::string_view name() const override { return "mem-init-list"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_first_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Colon; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::ClassBody
            || k == NodeKind::Root
            || k == NodeKind::NamespaceBody;
    }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!is_constructor_mem_init_colon(p, i)) return {};
        const Node* colon = peek(p, i);
        if (!is_punct(colon, PunctuatorId::Colon)) return {};

        // `last` is `args`, or the `...` of `Bs(b)...`: a pack expansion of
        // the whole mem-initializer ([class.base.init]/17), which
        // substitution expands like any other (#3241).
        struct InitSlot { std::size_t name, args, last; bool pack = false; };
        std::vector<InitSlot> slots;
        std::size_t j = index_alive_offset(p, i, 1);
        // `: e_(42)` / `: e_{42}` shapes both fold here. Brace-init
        // (`e_{42}`) arrives as `InitList` once `init-list`'s ctor-
        // mem-init clause runs.
        auto is_args_wrapper = [](const Node* n) {
            return n && (n->kind == NodeKind::ParenGroup
                         || n->kind == NodeKind::ParenExpr
                         || n->kind == NodeKind::InitList);
        };
        // `Bs{b}..., m(1)`: the braces and the dots are an element of a list already.
        auto is_expanded_braces = [](const Node* n) {
            return n && n->kind == NodeKind::PackExpansion && n->children.size() == 1
                && n->children[0] && n->children[0]->kind == NodeKind::InitList;
        };
        // Init slot name can be any of:
        //   * NameRef                — `m_(args)` or `B(args)` for
        //     an unqualified base
        //   * QualifiedName          — `n::B(args)` for a namespaced
        //     base (CB-235)
        //   * TemplateId             — `B<T>(args)` for a templated
        //     base name
        //   * QualifiedName wrapping a TemplateId — `n::B<T>(args)`
        auto is_init_slot_name = [](const Node* n) {
            return n && (n->kind == NodeKind::NameRef
                          || n->kind == NodeKind::QualifiedName
                          || n->kind == NodeKind::TemplateId);
        };
        while (j != static_cast<std::size_t>(-1)) {
            const Node* name = p.children[j].get();
            const std::size_t args_idx = index_alive_offset(p, j, 1);
            if (args_idx == static_cast<std::size_t>(-1)) break;
            const Node* args = p.children[args_idx].get();
            if (!is_init_slot_name(name)) break;
            const bool expanded = is_expanded_braces(args);
            if (!expanded && !is_args_wrapper(args)) break;
            slots.push_back({j, args_idx, args_idx, expanded});
            j = index_alive_offset(p, args_idx, 1);
            if (j == static_cast<std::size_t>(-1)) break;
            if (is_punct(p.children[j].get(), PunctuatorId::Ellipsis)) {
                slots.back().last = j;
                slots.back().pack = true;
                j = index_alive_offset(p, j, 1);
                if (j == static_cast<std::size_t>(-1)) break;
            }
            if (!is_punct(p.children[j].get(), PunctuatorId::Comma)) break;
            j = index_alive_offset(p, j, 1);
        }
        if (slots.empty()) return {};
        // `: A<1 | 2>(), V<B<1 | 4>>(), y(2)`: the next base is no name yet.
        for (std::size_t k = j; k < p.children.size(); ++k) {
            const Node* n = p.children[k].get();
            if (opens_list(n)) return {};
            if (n && (n->kind == NodeKind::Block || is_punct(n, PunctuatorId::Semicolon))) break;
        }

        // Dry-run validation FIRST: a malformed args-wrap in slot N
        // would have us bail with {} after slots [0..N-1] had their
        // names moved out, leaving null unique_ptrs behind. Reject
        // any unrecognised wrap shape up front, before committing.
        for (const InitSlot& s : slots) {
            const Node& wrap = *p.children[s.args];
            if (wrap.kind == NodeKind::ParenExpr) continue;
            if (wrap.kind == NodeKind::InitList || is_expanded_braces(&wrap)) continue;
            if (wrap.children.empty()) continue;
            if (wrap.children.size() == 1
                && wrap.children[0]->kind == NodeKind::ArgList) continue;
            if (wrap.children.size() == 1
                && is_expr_kind(wrap.children[0]->kind)) continue;
            return {};
        }

        // `j` is the cursor past the last consumed slot. If we exited
        // via "no comma", j is the raw position of that non-comma (or
        // SIZE_MAX). Compute the raw `last` consumed position from
        // the slots themselves.
        const std::size_t last_consumed = slots.back().last;
        auto rep = fresh(NodeKind::MemInitList, *colon, *p.children[last_consumed]);
        const auto append = [&](NodePtr mi, const InitSlot& s) {
            if (s.pack) {
                auto pack = fresh(NodeKind::PackExpansion, *mi, *mi);
                pack->children.push_back(std::move(mi));
                mi = std::move(pack);
            }
            rep->children.push_back(std::move(mi));
        };
        for (const InitSlot& s : slots) {
            auto mi = fresh(NodeKind::MemInit,
                            *p.children[s.name], *p.children[s.args]);
            mi->children.push_back(std::move(p.children[s.name]));
            if (is_expanded_braces(p.children[s.args].get())) {
                NodePtr braces = std::move(p.children[s.args]->children[0]);
                p.children[s.args] = std::move(braces);
            }
            Node& wrap = *p.children[s.args];
            // #872 — brace-init keeps its InitList as the MemInit's
            // initialiser: `h{1, 2, 3}` is list-initialisation
            // ([class.base.init]/7 → [dcl.init.list]), which prefers an
            // initializer_list constructor; flattening it into an
            // ArgList made the lowerer pick by arity and run NO ctor.
            // Consumers that only need the elements (base and
            // delegating mem-inits, scalar members) read the
            // InitList's children exactly as they read an ArgList's.
            if (wrap.kind == NodeKind::InitList) {
                mi->children.push_back(std::move(p.children[s.args]));
                append(std::move(mi), s);
                continue;
            }
            auto args_list = fresh(NodeKind::ArgList, wrap, wrap);
            if (wrap.kind == NodeKind::ParenExpr) {
                args_list->children.push_back(std::move(wrap.children[0]));
            } else if (wrap.children.size() == 1
                       && wrap.children[0]->kind == NodeKind::ArgList) {
                for (auto& a : wrap.children[0]->children) {
                    args_list->children.push_back(std::move(a));
                }
            } else if (wrap.children.size() == 1
                       && is_expr_kind(wrap.children[0]->kind)) {
                args_list->children.push_back(std::move(wrap.children[0]));
            }
            mi->children.push_back(std::move(args_list));
            append(std::move(mi), s);
        }
        return {last_consumed + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_mem_init_list_rule() { return std::make_unique<MemInitListRule>(); }
