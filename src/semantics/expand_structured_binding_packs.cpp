#include "semantics/expand_structured_binding_packs.h"

#include "semantics/ast_helpers.h"
#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/desugar_tuple_like_bindings.h"
#include "semantics/fold_constants.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"

#include <string>

namespace {

int pk_counter = 0;

NodePtr make_node_at(NodeKind k, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = k;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_name_ref(std::string_view text, const Node& src) {
    auto n = make_node_at(NodeKind::NameRef, src);
    n->text = text;
    return n;
}

NodePtr make_int_lit(std::int64_t v, const Node& src) {
    auto n = make_node_at(NodeKind::IntegerLit, src);
    n->int_value = v;
    return n;
}

// Determine the binding count `N` produced by the source type.
//   - Built-in array `T[N]`        → IntegerLit's int_value.
//   - Tuple-like `T` (THE predicate,
//     `is_tuple_like_binding_source`) → `tuple_size<T>::value`
//                                   (`tuple_like_binding_arity`).
//   - Otherwise a class           → its non-static data members.
// [dcl.struct.bind]/4 orders it so: a class that is tuple-like is
// sized by `tuple_size` whatever data members it has (#2725).
//
// Returns -1 on failure (source isn't recognisable as decomposable
// or its arity can't be determined statically).
//
// `type_spec` is the declaration's (#2783): the trigger asks
// `tuple_size<cv E>`, as the rewrite and the member-wise typer do; the
// count is read from the class's own `tuple_size`, which the library's
// cv forwarder repeats.
int infer_source_arity(const Node& src_type, SymbolTable& st,
                        const Scope* scope, const Node& type_spec) {
    bool e_const = false, e_volatile = false, reference = false;
    structured_binding_written_cv(type_spec, e_const, e_volatile, reference);
    if (is_tuple_like_binding_source(st, scope, src_type, e_const,
                                     e_volatile, reference))
        return tuple_like_binding_arity(st, scope, src_type);
    // Array source.
    if (src_type.kind == NodeKind::ArrayType
        && src_type.children.size() >= 2
        && src_type.children[1]) {
        const Node& sz = *src_type.children[1];
        if (sz.kind == NodeKind::IntegerLit) {
            return static_cast<int>(sz.int_value);
        }
        if (NodePtr folded = semantics::try_fold_constant(sz, st.target_info());
            folded && folded->kind == NodeKind::IntegerLit) {
            return static_cast<int>(folded->int_value);
        }
        return -1;
    }
    // Class aggregate source: count public data members on the
    // resolved class declaration. Skips through any wrapping cv /
    // ref qualifiers off the inferred type (those don't change the
    // field count).
    if (src_type.kind == NodeKind::NameRef
        || src_type.kind == NodeKind::QualifiedName) {
        std::vector<std::string_view> path;
        if (src_type.kind == NodeKind::NameRef) {
            path = {src_type.text};
        } else {
            for (const auto& c : src_type.children) {
                if (!c || c->kind != NodeKind::NameRef) {
                    path.clear();
                    break;
                }
                path.push_back(c->text);
            }
        }
        if (!path.empty()) {
            LookupRequest creq;
            creq.path = std::move(path);
            creq.from_scope = const_cast<Scope*>(scope);
            creq.kind = LookupKind::Ordinary;
            LookupResult cres = lookup(st, creq);
            if (cres.found_any() && !cres.is_ambiguous) {
                for (const Declaration* d : cres.candidates) {
                    if (d->kind != DeclKind::Type) continue;
                    if (!d->ast_node) continue;
                    if (d->ast_node->kind != NodeKind::ClassDecl) continue;
                    const Node* body = nullptr;
                    for (const auto& c : d->ast_node->children) {
                        if (c && c->kind == NodeKind::ClassBody) {
                            body = c.get();
                            break;
                        }
                    }
                    if (!body) continue;
                    int count = 0;
                    for (const auto& c : body->children) {
                        // #785 — wrapped `mutable` / `alignas` members count.
                        if (ast_helpers::nonstatic_data_member(c.get())) ++count;
                    }
                    return count;
                }
            }
        }
    }
    return -1;
}

// True iff `n` mentions the name `name` (a binding pack inside a
// pattern).
bool mentions_name(const Node& n, std::string_view name) {
    if (n.kind == NodeKind::NameRef && n.text == name) return true;
    for (const auto& c : n.children)
        if (c && mentions_name(*c, name)) return true;
    return false;
}

void rename_in_place(Node& n, std::string_view from, std::string_view to) {
    if (n.kind == NodeKind::NameRef && n.text == from) {
        n.text = to;
        n.resolved_decl = nullptr;
        n.is_dependent = false;
    }
    for (auto& c : n.children)
        if (c) rename_in_place(*c, from, to);
}

// #2742 — one element of an expansion: the pattern with the pack
// replaced by one synth binding ([temp.variadic]/8).
NodePtr pattern_element(const Node& pattern, std::string_view pack_name,
                        std::string_view synth) {
    NodePtr copy = deep_copy(pattern);
    rename_in_place(*copy, pack_name, synth);
    return copy;
}

// #2742 — a fold expression over the binding pack ([expr.prim.fold]/3):
// `(r op ...)` is `r0 op (r1 op r2)`, `(... op r)` `(r0 op r1) op r2`,
// and the binary forms start from the init. An empty unary fold is
// `true` for `&&`, `false` for `||` and `void()` for `,`; any other
// empty unary fold is ill-formed and stays as written. The same layout
// substitute.cpp expands a template pack's fold with.
NodePtr expand_fold(const Node& fold, std::string_view pack_name,
                    const std::vector<std::string_view>& synth_names) {
    const int form = static_cast<int>(fold.int_value);
    bool is_left = form == 1 || form == 3;
    const Node* pack_side = nullptr;
    const Node* init_side = nullptr;
    if (form == 0 || form == 1) {
        if (fold.children[0] && mentions_name(*fold.children[0], pack_name))
            pack_side = fold.children[0].get();
    } else if (fold.children.size() >= 2 && fold.children[0]
               && fold.children[1]) {
        // Both binary shapes parse alike: the side naming the pack
        // decides the direction.
        if (mentions_name(*fold.children[0], pack_name)) {
            pack_side = fold.children[0].get();
            init_side = fold.children[1].get();
            is_left = false;
        } else if (mentions_name(*fold.children[1], pack_name)) {
            pack_side = fold.children[1].get();
            init_side = fold.children[0].get();
            is_left = true;
        }
    }
    if (!pack_side) return nullptr;
    const PunctuatorId op = fold.punct_id;
    if (synth_names.empty() && !init_side) {
        if (op == PunctuatorId::LogicalAnd || op == PunctuatorId::LogicalOr) {
            auto lit = make_node_at(NodeKind::BoolLit, fold);
            lit->keyword_id = op == PunctuatorId::LogicalAnd ? KeywordId::True
                                                             : KeywordId::False;
            return lit;
        }
        if (op == PunctuatorId::Comma) return make_int_lit(0, fold);
        return nullptr;
    }
    // The comma operator is a `CommaExpr`, never a `BinaryOp` (CB-220).
    const auto combine = [&](NodePtr l, NodePtr r) {
        auto b = make_node_at(op == PunctuatorId::Comma ? NodeKind::CommaExpr
                                                        : NodeKind::BinaryOp,
                              fold);
        b->punct_id = op;
        b->children.push_back(std::move(l));
        b->children.push_back(std::move(r));
        return b;
    };
    NodePtr acc = init_side ? deep_copy(*init_side) : nullptr;
    if (is_left) {
        for (std::string_view nm : synth_names) {
            NodePtr e = pattern_element(*pack_side, pack_name, nm);
            acc = acc ? combine(std::move(acc), std::move(e)) : std::move(e);
        }
    } else {
        for (auto it = synth_names.rbegin(); it != synth_names.rend(); ++it) {
            NodePtr e = pattern_element(*pack_side, pack_name, *it);
            acc = acc ? combine(std::move(e), std::move(acc)) : std::move(e);
        }
    }
    return acc;
}

// Walk the subtree rooted at `n` and rewrite every node referencing
// `pack_name` into its expanded form. `synth_names` is the list of
// substitute names that replace the pack at use sites.
//
// Rewrites:
//   - `PackExpansion(NameRef pack_name)` appearing as a CHILD of
//     `parent` is spliced into the parent's children at that
//     position: one NameRef per synth replaces it. The walker
//     processes parent.children[] indexed loop so the splice
//     advances correctly.
//   - `PackIndex(NameRef pack_name, Expr i)` becomes
//     `NameRef synth[i]` after folding `i` to a constant.
//   - `SizeofPack(NameRef pack_name)` becomes
//     `IntegerLit synth_names.size()`.
//
// Patterns more complex than a bare `NameRef pack` inside a
// PackExpansion (e.g. `f(pack)...`) are out of MVP scope.
void rewrite_uses(Node& parent,
                   std::string_view pack_name,
                   const std::vector<std::string_view>& synth_names, const target::TargetInfo& ti) {
    for (std::size_t i = 0; i < parent.children.size();) {
        if (!parent.children[i]) { ++i; continue; }
        Node& c = *parent.children[i];

        // PackExpansion(pattern) — splice in one copy of the pattern
        // per synth binding (#2742: any pattern naming the pack, `f(r)
        // ...` / `(r * 2)...`, not only a bare `r...`).
        if (c.kind == NodeKind::PackExpansion
            && c.children.size() == 1
            && c.children[0]
            && mentions_name(*c.children[0], pack_name)) {
            // Build the replacement list and splice into parent.
            std::vector<NodePtr> rep;
            rep.reserve(synth_names.size());
            for (std::string_view nm : synth_names) {
                rep.push_back(pattern_element(*c.children[0], pack_name, nm));
            }
            parent.children.erase(parent.children.begin() +
                                    static_cast<std::ptrdiff_t>(i));
            parent.children.insert(parent.children.begin() +
                                       static_cast<std::ptrdiff_t>(i),
                                   std::make_move_iterator(rep.begin()),
                                   std::make_move_iterator(rep.end()));
            i += rep.size();
            continue;
        }
        // PackIndex(NameRef pack_name, Expr idx) — replace with
        // NameRef synth[idx].
        if (c.kind == NodeKind::PackIndex
            && c.children.size() == 2
            && c.children[0]
            && c.children[0]->kind == NodeKind::NameRef
            && c.children[0]->text == pack_name) {
            std::int64_t n = -1;
            bool n_ok = false;
            if (c.children[1]->kind == NodeKind::IntegerLit) {
                n = c.children[1]->int_value;
                n_ok = true;
            } else if (NodePtr folded =
                            semantics::try_fold_constant(*c.children[1], ti);
                       folded && folded->kind == NodeKind::IntegerLit) {
                n = folded->int_value;
                n_ok = true;
            }
            if (n_ok && n >= 0
                && static_cast<std::size_t>(n) < synth_names.size()) {
                parent.children[i] =
                    make_name_ref(synth_names[static_cast<std::size_t>(n)], c);
            }
            ++i;
            continue;
        }
        // #2742 — FoldExpr over the pack: the expanded chain.
        if (c.kind == NodeKind::FoldExpr && !c.children.empty()) {
            if (NodePtr chain = expand_fold(c, pack_name, synth_names)) {
                parent.children[i] = std::move(chain);
                ++i;
                continue;
            }
        }
        // SizeofPack(NameRef pack_name) — replace with IntegerLit.
        if (c.kind == NodeKind::SizeofPack
            && !c.children.empty()
            && c.children[0]
            && c.children[0]->kind == NodeKind::NameRef
            && c.children[0]->text == pack_name) {
            parent.children[i] = make_int_lit(
                static_cast<std::int64_t>(synth_names.size()), c);
            ++i;
            continue;
        }
        rewrite_uses(c, pack_name, synth_names, ti);
        ++i;
    }
}

// Re-point the pack binding's existing Declaration (registered by
// scope_builder) to NOTHING — its synth bindings are the real
// ones now. We can't easily unregister a Declaration from the
// scope's name table, so we leave the Declaration in place but
// clear its synthesized_type / ast_node so any stragglers fail
// loudly rather than silently using the wrong type.
void drop_pack_decl(Scope* parent_scope, std::string_view name,
                     const Node& sbd_ast, const target::TargetInfo& ti) {
    if (!parent_scope) return;
    const auto* hit = parent_scope->find_direct(name);
    if (!hit) return;
    for (Declaration* d : *hit) {
        if (d->ast_node == &sbd_ast) {
            d->ast_node = nullptr;
            d->synthesized_type.reset();
        }
    }
}

struct Walker {
    SymbolTable& st;
    Scope* current = nullptr;
    // #2742 — null for the build_scopes leg; the late leg hands the
    // registry so `infer_type` reaches an instance's types.
    const InstanceRegistry* registry = nullptr;
    int expanded = 0;

    // `header_stmt`: when `n` is the Block the parser wraps around a
    // structured binding init-statement (#2720), the `if` / `switch` /
    // `for` owning it -- the binding's uses are in ITS later slots.
    void visit(Node& n, Node* header_stmt = nullptr) {
        Scope* saved = current;
        if (Scope* inner = st.scope_for(&n)) {
            current = inner;
        }
        const bool control = n.kind == NodeKind::IfStmt
            || n.kind == NodeKind::SwitchStmt
            || n.kind == NodeKind::ForStmt;
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            if (!n.children[i]) continue;
            Node& c = *n.children[i];
            if (c.kind == NodeKind::StructuredBindingDecl) {
                expand_pack_binding(n, i, header_stmt);
            }
            visit(*n.children[i],
                  control && i == 0 && c.kind == NodeKind::Block ? &n
                                                                  : nullptr);
        }
        current = saved;
    }

    // Detect a pack binding inside an SBD and (if found) expand it
    // in place plus rewrite uses in the parent block (and, for an
    // init-statement, in the rest of its control statement).
    void expand_pack_binding(Node& parent, std::size_t sbd_idx,
                             Node* header_stmt) {
        Node& sbd = *parent.children[sbd_idx];
        if (sbd.children.size() < 3) return;
        Node& bracket = *sbd.children[1];
        const Node& init = *sbd.children[2];
        if (bracket.kind != NodeKind::BracketGroup) return;

        // Find the pack position (at most one).
        std::size_t pack_idx = SIZE_MAX;
        std::size_t non_pack_count = 0;
        for (std::size_t k = 0; k < bracket.children.size(); ++k) {
            const Node* c = bracket.children[k].get();
            if (!c || c->kind != NodeKind::NameRef) continue;
            if (c->is_pack) {
                pack_idx = k;
            } else {
                ++non_pack_count;
            }
        }
        if (pack_idx == SIZE_MAX) return;

        // Resolve init's type and determine N.
        NodePtr src_type = infer_type(init, st, current, registry);
        if (!src_type) return;
        // #2742 — a dependent E is sized per instance (the late leg):
        // `T s` has no arity in the template, and `std::tuple<T, Ts...>`
        // none that one instance's would share.
        if (type_names_template_parameter(*src_type, st, current)) return;
        int total = infer_source_arity(*src_type, st, current,
                                       *sbd.children[0]);
        if (total < 0) return;
        if (total < static_cast<int>(non_pack_count)) return;
        const std::size_t pack_size = static_cast<std::size_t>(total)
                                       - non_pack_count;

        // Generate synth names; register a Declaration per synth in
        // the parent scope so scope-builder-style lookup finds them.
        std::vector<std::string_view> synth_names;
        synth_names.reserve(pack_size);
        const int k_id = ++pk_counter;
        ++expanded;
        const std::string_view pack_name = bracket.children[pack_idx]->text;
        for (std::size_t i = 0; i < pack_size; ++i) {
            std::string nm = "__pk_" + std::to_string(k_id) + "_" +
                              std::to_string(i);
            synth_names.push_back(st.intern(nm));
        }

        // Rebuild the BracketGroup with the pack expanded.
        std::vector<NodePtr> new_brackets;
        new_brackets.reserve(non_pack_count + pack_size);
        for (std::size_t k = 0; k < bracket.children.size(); ++k) {
            if (k == pack_idx) {
                // Insert synth NameRefs at the pack position.
                for (std::string_view nm : synth_names) {
                    new_brackets.push_back(make_name_ref(nm, *bracket.children[k]));
                }
            } else {
                new_brackets.push_back(std::move(bracket.children[k]));
            }
        }
        bracket.children = std::move(new_brackets);

        // Register synth bindings as Declarations in the parent
        // scope so subsequent passes (resolver, lowerer) see them.
        // They borrow the SBD as their `ast_node` — the lowerer's
        // structured-binding path keys on `ast_node == &sbd` to
        // find the binding's Declaration.
        for (std::string_view nm : synth_names) {
            Declaration* d = st.make_declaration(nm, DeclKind::Variable,
                                                   current, &sbd);
            d->location = sbd.start_loc;
        }

        // Clear the pack name's original Declaration so leftover
        // uses surface as a hard error (rather than silently
        // referencing an empty Declaration).
        drop_pack_decl(current, pack_name, sbd, st.target_info());

        // Rewrite uses of the pack in the parent's subsequent
        // children. (The SBD itself doesn't reference its own
        // pack outside the bracket, so we can safely skip [0, sbd_idx].)
        for (std::size_t k = sbd_idx + 1; k < parent.children.size(); ++k) {
            if (parent.children[k]) {
                rewrite_uses(*parent.children[k], pack_name, synth_names, st.target_info());
            }
        }
        if (header_stmt) {
            for (std::size_t k = 1; k < header_stmt->children.size(); ++k) {
                if (header_stmt->children[k]) {
                    rewrite_uses(*header_stmt->children[k], pack_name,
                                 synth_names, st.target_info());
                }
            }
        }
    }
};

}  // namespace

void expand_structured_binding_packs(SymbolTable& st, Node& root) {
    pk_counter = 0;
    Walker w{st, &st.root()};
    w.visit(root);
}

int expand_structured_binding_packs_late(SymbolTable& st, Node& tree,
                                         const InstanceRegistry* registry) {
    // `pk_counter` is NOT reset: a late expansion lands in a scope the
    // early leg may already have given a `__pk_K_i`.
    Walker w{st, &st.root(), registry};
    w.visit(tree);
    return w.expanded;
}
