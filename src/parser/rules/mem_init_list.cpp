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
        if (i < 2) return {};
        // Look-back via alive offsets — tombstones from prior firings
        // are skipped transparently.
        int back = 1;
        const Node* one_back = peek(p, i, -1);
        if (is_kw(one_back, KeywordId::Try)) {
            back = 2;
            one_back = peek(p, i, -back);
        }
        // #2010 — skip a trailing requires-clause between the ctor
        // head and the `:` (`template<class U> S(U u) requires C<U>
        // : v(u) {}`); it follows any exception specifier
        // ([dcl.decl]/4), so it is peeled first. ctor-def absorbs it.
        {
            const std::size_t term = index_alive_offset(p, i, -back);
            const std::size_t kw = requires_clause_start(p, term);
            if (kw != static_cast<std::size_t>(-1)) {
                int span = 0;
                for (std::size_t k = kw; k < term; ++k) {
                    if (p.children.kind_at(k) < kNodeKindSlots) ++span;
                }
                back += span + 1;
                one_back = peek(p, i, -back);
            }
        }
        // Skip over a noexcept exception specifier sitting between
        // the ctor parens and the `:`. The form is one of:
        //   * `noexcept`                       — bare keyword
        //   * `noexcept ( ParenGroup-or-Expr )` — keyword + a wrap
        //   * `NoexceptExpr(true|0|1)`         — already folded
        // Each step pushes `back` past one or two siblings. Without
        // this peel, `vector() noexcept(noexcept(Allocator())) :
        // _data(nullptr), …` fails to match the [Name, ParenGroup,
        // `:`] shape — leaving the mem-inits as raw tokens which
        // a downstream ctor-def rule eventually misreads as a
        // separate inline CtorDef for `_data` / `_alloc` / etc.
        auto is_paren_wrap = [](const Node* n) {
            return n
                && (n->kind == NodeKind::ParenGroup
                     || n->kind == NodeKind::ParenExpr);
        };
        if (one_back && one_back->kind == NodeKind::NoexceptExpr) {
            ++back;
            one_back = peek(p, i, -back);
        } else if (is_paren_wrap(one_back)) {
            // Could be the params ParenGroup OR a noexcept-spec
            // ParenGroup. Distinguish by what sits before it: if
            // the next-back is `noexcept`, peel both.
            const Node* maybe_noexcept = peek(p, i, -(back + 1));
            if (is_kw(maybe_noexcept, KeywordId::Noexcept)) {
                back += 2;
                one_back = peek(p, i, -back);
            }
        } else if (is_kw(one_back, KeywordId::Noexcept)) {
            ++back;
            one_back = peek(p, i, -back);
        }
        const Node* head_pg = peek(p, i, -back);
        const Node* head_name = peek(p, i, -(back + 1));
        if (!head_name || (head_name->kind != NodeKind::NameRef
                            && head_name->kind != NodeKind::QualifiedName)) return {};
        // CB-183.b — accept ParenExpr too: `Cls(nullptr_t) :
        // p_(nullptr) {}` had its `(nullptr_t)` folded by paren-expr
        // before ctor-def fired, so the ctor-head is now
        // `NameRef + ParenExpr` instead of `NameRef + ParenGroup`.
        // is_func_param_paren / take_param_list_from already accept
        // the same ParenExpr shape downstream.
        if (!head_pg
            || (head_pg->kind != NodeKind::ParenGroup
                 && head_pg->kind != NodeKind::ParenExpr)) return {};

        const Node* colon = peek(p, i);
        if (!is_punct(colon, PunctuatorId::Colon)) return {};

        struct InitSlot { std::size_t name, args; };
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
            if (!is_args_wrapper(args)) break;
            slots.push_back({j, args_idx});
            j = index_alive_offset(p, args_idx, 1);
            if (j == static_cast<std::size_t>(-1)) break;
            if (!is_punct(p.children[j].get(), PunctuatorId::Comma)) break;
            j = index_alive_offset(p, j, 1);
        }
        if (slots.empty()) return {};

        // Dry-run validation FIRST: a malformed args-wrap in slot N
        // would have us bail with {} after slots [0..N-1] had their
        // names moved out, leaving null unique_ptrs behind. Reject
        // any unrecognised wrap shape up front, before committing.
        for (const InitSlot& s : slots) {
            const Node& wrap = *p.children[s.args];
            if (wrap.kind == NodeKind::ParenExpr) continue;
            if (wrap.kind == NodeKind::InitList) continue;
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
        const std::size_t last_consumed = slots.back().args;
        auto rep = fresh(NodeKind::MemInitList, *colon, *p.children[last_consumed]);
        for (const InitSlot& s : slots) {
            auto mi = fresh(NodeKind::MemInit,
                            *p.children[s.name], *p.children[s.args]);
            mi->children.push_back(std::move(p.children[s.name]));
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
                rep->children.push_back(std::move(mi));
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
            rep->children.push_back(std::move(mi));
        }
        return {last_consumed + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_mem_init_list_rule() { return std::make_unique<MemInitListRule>(); }
