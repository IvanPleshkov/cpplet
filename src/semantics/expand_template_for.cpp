#include "semantics/expand_template_for.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/specialize.h"
#include "semantics/symbol_table.h"

#include <string>

namespace semantics {

namespace {

// Does `n` introduce a declaration named `var_name` into the scope
// it sits in? Used to stop substitution at a shadowing binding
// (#361) — a `ParamList` answers for its whole parameter set so the
// sibling body of a lambda/function is covered too.
bool declares_name(const Node& n, std::string_view var_name) {
    if ((n.kind == NodeKind::VarDecl || n.kind == NodeKind::ParamDecl)
        && n.children.size() >= 2
        && n.children[1]
        && n.children[1]->kind == NodeKind::NameRef
        && n.children[1]->text == var_name) {
        return true;
    }
    if (n.kind == NodeKind::ParamList) {
        for (const auto& c : n.children) {
            if (c && declares_name(*c, var_name)) return true;
        }
    }
    return false;
}

// Deep-copy `subtree`, replacing every `NameRef` whose `text` matches
// `var_name` with a fresh deep-copy of `replacement`. Other nodes are
// copied verbatim. Used to splice the per-iteration value into the
// body so loop-var references in the body become the actual constant
// (or expression) — enabling the body's AST-fold-time metafunctions
// to see a literal arg.
//
// #361 — the match is on `text`, so it must not fire on a `NameRef`
// that isn't a *use of the loop variable*:
//   * the member-name child of a `MemberAccess` (`obj.e` / `p->e`),
//   * a non-leading component of a `QualifiedName` (`X::e`),
//   * the declarator name of a `VarDecl` / `ParamDecl` (`int e = …`),
// and it must stop entirely once a nested declaration shadows the
// loop variable (`{ int e = 10; use(e); }`). `no_subst` carries that
// "this subtree no longer names the loop variable" state down.
NodePtr deep_copy_with_substitution(const Node& subtree,
                                      std::string_view var_name,
                                      const Node& replacement,
                                      bool no_subst = false) {
    if (!no_subst && subtree.kind == NodeKind::NameRef
        && subtree.text == var_name) {
        return deep_copy(replacement);
    }
    auto out = std::make_unique<Node>();
    out->kind = subtree.kind;
    out->start_loc = subtree.start_loc;
    out->end_loc = subtree.end_loc;
    out->keyword_id = subtree.keyword_id;
    out->punct_id = subtree.punct_id;
    out->text = subtree.text;
    out->int_value = subtree.int_value;
    out->float_value = subtree.float_value;
    out->ud_suffix = subtree.ud_suffix;
    out->type_modifiers = subtree.type_modifiers;
    out->is_dependent = subtree.is_dependent;
    out->is_pack = subtree.is_pack;
    out->is_defaulted = subtree.is_defaulted;
    out->is_noexcept = subtree.is_noexcept;
    out->is_final = subtree.is_final;
    out->is_pure_virtual = subtree.is_pure_virtual;
    out->is_deleted = subtree.is_deleted;
    out->deleted_reason = subtree.deleted_reason;
    out->is_destructor_name = subtree.is_destructor_name;
    out->is_rewritten_eq = subtree.is_rewritten_eq;
    out->is_rewritten_spaceship = subtree.is_rewritten_spaceship;
    out->is_default_filled_arg = subtree.is_default_filled_arg;
    out->resolved_decl = subtree.resolved_decl;
    out->children.reserve(subtree.children.size());
    // A declaration among the children shadows the loop variable for
    // every *later* sibling (its own initialiser still sees the outer
    // name, matching [basic.scope.pdecl]).
    bool shadowed = no_subst;
    for (std::size_t i = 0; i < subtree.children.size(); ++i) {
        const auto& c = subtree.children[i];
        if (!c) {
            out->children.push_back(nullptr);
            continue;
        }
        bool child_no_subst = shadowed;
        if (!child_no_subst && i == 1) {
            // Slot 1 is the member name of a `MemberAccess` and the
            // declarator name of a `VarDecl` / `ParamDecl` — never a
            // use of the loop variable.
            child_no_subst = subtree.kind == NodeKind::MemberAccess
                          || subtree.kind == NodeKind::VarDecl
                          || subtree.kind == NodeKind::ParamDecl;
        }
        if (!child_no_subst && i > 0
            && subtree.kind == NodeKind::QualifiedName) {
            child_no_subst = true;
        }
        out->children.push_back(
            deep_copy_with_substitution(*c, var_name, replacement,
                                          child_no_subst));
        if (!shadowed && declares_name(*c, var_name)) shadowed = true;
    }
    return out;
}

NodePtr expand_one(const Node& tfor) {
    if (tfor.children.size() < 4) return nullptr;
    const Node& name_slot = *tfor.children[1];
    const Node& range = *tfor.children[2];
    const Node& body = *tfor.children[3];
    if (name_slot.kind != NodeKind::NameRef) return nullptr;
    if (range.kind != NodeKind::InitList) return nullptr;
    const std::string_view var_name = name_slot.text;

    // P1306 semantics — each iteration's body is a separately
    // compiled copy with the loop variable substituted by the
    // current element. We splice the element directly into NameRef
    // sites in the body so AST-fold-time metafunctions see a
    // literal (`identifier_of(m)` where `m` got `^^Foo` substituted
    // can fold to the StringLit `"Foo"`).
    auto out = std::make_unique<Node>();
    out->kind = NodeKind::Block;
    out->start_loc = tfor.start_loc;
    out->end_loc = tfor.end_loc;
    for (const auto& elem : range.children) {
        if (!elem) continue;
        auto iter_body = deep_copy_with_substitution(body, var_name, *elem);
        // Wrap each iteration in its own Block so a `break` /
        // `continue` inside the body (not standard for template-for
        // but the user may have one anyway) doesn't escape the
        // unrolled chain. The wrapper Block also gives us a clean
        // scope frame per iteration.
        auto iter_block = std::make_unique<Node>();
        iter_block->kind = NodeKind::Block;
        iter_block->start_loc = tfor.start_loc;
        iter_block->end_loc = tfor.end_loc;
        if (iter_body->kind == NodeKind::Block) {
            // Body already a Block — move its children straight in
            // so the user's local var decls remain at the right
            // scope depth.
            for (auto& c : iter_body->children) {
                if (c) iter_block->children.push_back(std::move(c));
            }
        } else {
            iter_block->children.push_back(std::move(iter_body));
        }
        out->children.push_back(std::move(iter_block));
    }
    return out;
}

void walk(Node& node) {
    // Post-order: descend first so nested template-fors inside the
    // body of an outer template-for get expanded before we rewrite
    // the outer one (whose body deep-copy would otherwise duplicate
    // unresolved inner TemplateForStmts N times).
    for (auto& c : node.children) {
        if (c) walk(*c);
    }
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        Node* c = node.children[i].get();
        if (!c || c->kind != NodeKind::TemplateForStmt) continue;
        if (auto rep = expand_one(*c)) {
            node.children[i] = std::move(rep);
        }
    }
}

}  // namespace

void expand_template_for(Node& root) {
    walk(root);
}

// ---------------------------------------------------------------------
// Tuple-like ranges — `template for (auto x : tup) body` where `tup`
// has `std::tuple_size<T>` specialisation.
// ---------------------------------------------------------------------

namespace {

int tfor_counter = 0;

// Mirror of `expand_structured_binding_packs::infer_source_arity`
// — kept inline here to avoid a cross-pass header coupling.
// Returns the static binding count for `src_type` (array bound,
// aggregate field count, or `tuple_size<T>::value`); -1 when the
// arity isn't statically known.
int tfor_infer_arity(const Node& src_type, SymbolTable& st,
                      const Scope* scope) {
    if (src_type.kind == NodeKind::ArrayType
        && src_type.children.size() >= 2
        && src_type.children[1]) {
        const Node& sz = *src_type.children[1];
        if (sz.kind == NodeKind::IntegerLit) {
            return static_cast<int>(sz.int_value);
        }
        if (NodePtr folded = try_fold_constant(sz);
            folded && folded->kind == NodeKind::IntegerLit) {
            return static_cast<int>(folded->int_value);
        }
        return -1;
    }
    // Class aggregate: count own data-member-shaped children.
    auto count_class_fields = [](const Declaration& d) -> int {
        if (!d.ast_node || d.ast_node->kind != NodeKind::ClassDecl) {
            return -1;
        }
        const Node* body = nullptr;
        for (const auto& c : d.ast_node->children) {
            if (c && c->kind == NodeKind::ClassBody) {
                body = c.get();
                break;
            }
        }
        if (!body) return -1;
        int count = 0;
        for (const auto& c : body->children) {
            if (!c) continue;
            if (c->kind == NodeKind::VarDecl
                || c->kind == NodeKind::BitFieldDecl
                || c->kind == NodeKind::FieldDecl) {
                ++count;
            }
        }
        return count;
    };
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
                    int n = count_class_fields(*d);
                    if (n >= 0) return n;
                }
            }
        }
    }
    // Tuple-like probe via std::tuple_size<T>.
    if (src_type.kind != NodeKind::NameRef
        && src_type.kind != NodeKind::QualifiedName
        && src_type.kind != NodeKind::TemplateId) {
        return -1;
    }
    LookupRequest req;
    req.path = {std::string_view{"std"}, std::string_view{"tuple_size"}};
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return -1;
    Declaration* primary = nullptr;
    for (const Declaration* d : res.candidates) {
        if (d->kind == DeclKind::Type && d->is_template
            && !d->is_specialization) {
            primary = const_cast<Declaration*>(d);
            break;
        }
    }
    if (!primary) return -1;
    std::vector<const Node*> args = {&src_type};
    SpecMatch match = select_specialization(st, *primary, args);
    if (!match.spec || !match.spec->ast_node) return -1;
    const Node& sp_ast = *match.spec->ast_node;
    if (sp_ast.kind != NodeKind::ClassDecl) return -1;
    for (const auto& c : sp_ast.children) {
        if (!c || c->kind != NodeKind::BaseSpec) continue;
        if (c->children.empty() || !c->children[0]) continue;
        const Node* base = c->children[0].get();
        if (base->kind != NodeKind::TemplateId
            || base->children.size() < 2
            || !base->children[1]) continue;
        const Node& targs = *base->children[1];
        if (targs.kind != NodeKind::TemplateArgList) continue;
        if (targs.children.size() < 2 || !targs.children[1]) continue;
        const Node* v = targs.children[1].get();
        if (v && v->kind == NodeKind::NameRef) {
            auto mit = match.spec_mapping.find(v->text);
            if (mit != match.spec_mapping.end() && mit->second) {
                v = mit->second;
            }
        }
        if (v && v->kind == NodeKind::IntegerLit) {
            return static_cast<int>(v->int_value);
        }
        if (v) {
            if (NodePtr folded = try_fold_constant(*v);
                folded && folded->kind == NodeKind::IntegerLit) {
                return static_cast<int>(folded->int_value);
            }
        }
    }
    return -1;
}

NodePtr tfor_make_node(NodeKind k, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = k;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr tfor_name_ref(std::string_view text, const Node& src) {
    auto n = tfor_make_node(NodeKind::NameRef, src);
    n->text = text;
    return n;
}

NodePtr tfor_int_lit(std::int64_t v, const Node& src) {
    auto n = tfor_make_node(NodeKind::IntegerLit, src);
    n->int_value = v;
    return n;
}

NodePtr tfor_auto_type(const Node& src) {
    auto n = tfor_make_node(NodeKind::BuiltinType, src);
    n->keyword_id = KeywordId::Auto;
    return n;
}

// `auto&` wrapper — used for both the hidden range alias (so it
// binds to the source object instead of copying) and the per-iter
// loop variable (matching the C++ standard's binding rules, where
// the loop variable's type is the same as the user-written one;
// for `auto x : tup` it's `auto` by value, but `get<i>` returns
// `T&` so we always bind by reference to keep semantics simple).
NodePtr tfor_auto_ref_type(const Node& src) {
    auto n = tfor_make_node(NodeKind::ReferenceType, src);
    n->children.push_back(tfor_auto_type(src));
    return n;
}

// `get<i>(__range)` shape — matches the tuple-like `[dcl.struct.
// bind]/4.1` desugaring used by `desugar_tuple_like_bindings`.
NodePtr tfor_make_get_call(std::int64_t i, std::string_view range_name,
                            const Node& src) {
    auto callee = tfor_make_node(NodeKind::TemplateId, src);
    callee->children.push_back(tfor_name_ref("get", src));
    auto args_t = tfor_make_node(NodeKind::TemplateArgList, src);
    args_t->children.push_back(tfor_int_lit(i, src));
    callee->children.push_back(std::move(args_t));
    auto call = tfor_make_node(NodeKind::CallExpr, src);
    call->children.push_back(std::move(callee));
    auto args = tfor_make_node(NodeKind::ArgList, src);
    args->children.push_back(tfor_name_ref(range_name, src));
    call->children.push_back(std::move(args));
    return call;
}

// `__range[i]` shape — used for raw built-in arrays. cpplet's
// subscript path handles array indexing directly without going
// through `std::get`.
NodePtr tfor_make_subscript(std::int64_t i, std::string_view range_name,
                             const Node& src) {
    auto sub = tfor_make_node(NodeKind::SubscriptExpr, src);
    sub->children.push_back(tfor_name_ref(range_name, src));
    sub->children.push_back(tfor_int_lit(i, src));
    return sub;
}

NodePtr tfor_var_decl(NodePtr type, std::string_view name,
                       NodePtr init, const Node& src) {
    auto n = tfor_make_node(NodeKind::VarDecl, src);
    n->children.push_back(std::move(type));
    n->children.push_back(tfor_name_ref(name, src));
    if (init) n->children.push_back(std::move(init));
    return n;
}

struct TupleWalker {
    SymbolTable& st;
    Scope* current = nullptr;

    void visit(Node& n) {
        Scope* saved = current;
        if (Scope* inner = st.scope_for(&n)) {
            current = inner;
        }
        for (std::size_t i = 0; i < n.children.size(); ) {
            if (!n.children[i]) { ++i; continue; }
            Node& c = *n.children[i];
            if (c.kind == NodeKind::TemplateForStmt
                && try_expand_tuple(n, i)) {
                // Don't advance — the replacement at slot i is now
                // a Block we still want to descend into.
                continue;
            }
            visit(c);
            ++i;
        }
        current = saved;
    }

    bool try_expand_tuple(Node& parent, std::size_t idx) {
        Node& tfor = *parent.children[idx];
        if (tfor.children.size() != 4) return false;
        const Node& name_slot = *tfor.children[1];
        Node& range = *tfor.children[2];
        const Node& body = *tfor.children[3];
        if (name_slot.kind != NodeKind::NameRef) return false;
        // InitList ranges were handled by the pre-pass; pack
        // expansions are unrolled at substitute time.
        if (range.kind == NodeKind::InitList) return false;
        if (range.kind == NodeKind::PackExpansion) return false;

        // Infer range type + tuple arity.
        NodePtr src_type = infer_type(range, st, current);
        if (!src_type) return false;
        const Node* probe_t = src_type.get();
        // Peel a single Reference / cv wrapper — the tuple-size
        // lookup needs the bare class form.
        if (probe_t->kind == NodeKind::ReferenceType
            && !probe_t->children.empty()
            && probe_t->children[0]) {
            probe_t = probe_t->children[0].get();
        }
        if (probe_t->kind == NodeKind::QualifiedType
            && !probe_t->children.empty()
            && probe_t->children[0]) {
            probe_t = probe_t->children[0].get();
        }
        int N = tfor_infer_arity(*probe_t, st, current);
        if (N < 0) return false;
        // Raw arrays use subscript indexing (`__range[i]`); other
        // sources (tuple-like / aggregates) go through `get<i>`.
        const bool is_array = (probe_t->kind == NodeKind::ArrayType);

        const std::string_view var_name = name_slot.text;
        const int k = ++tfor_counter;
        const std::string_view range_name =
            st.intern("__tfor_range_" + std::to_string(k));

        // Build the replacement Block:
        //   {
        //       auto& __tfor_range_K = orig_range;
        //       { auto& <var> = get<0>(__tfor_range_K); body }
        //       …
        //   }
        // The outer Block gets its own Scope so __tfor_range_K
        // is lookup-able by the per-iter `get<i>` callsites.
        auto outer = tfor_make_node(NodeKind::Block, tfor);
        Scope* outer_scope = st.make_scope(ScopeKind::Block,
                                              current, outer.get());
        st.bind_node_scope(outer.get(), outer_scope);

        // Steal the range NodePtr out of the TemplateForStmt's
        // children — we're replacing tfor in `parent` so the
        // original storage is about to be discarded anyway.
        NodePtr range_init = std::move(tfor.children[2]);
        // Give the hidden alias a CONCRETE lvalue-reference type built
        // from the already-inferred `src_type`, rather than a bare
        // `auto&` that defers to a later `resolve_auto` pass. For the
        // raw-array case the subscript `__tfor_range_K[i]` reads the
        // alias Variable's type directly at lowering time; when the
        // auto-resolution happened to be skipped the base came up
        // type-less and the subscript lowered to a Placeholder
        // ("subscript: base has no type"), giving a non-deterministic
        // run-to-run failure. Stamping the type here makes it
        // deterministic. The referent is `src_type` with a single
        // outer reference peeled (so we don't double-wrap an already-
        // reference range type).
        const Node* alias_referent = src_type.get();
        if (alias_referent->kind == NodeKind::ReferenceType
            && !alias_referent->children.empty()
            && alias_referent->children[0]) {
            alias_referent = alias_referent->children[0].get();
        }
        NodePtr alias_type = tfor_make_node(NodeKind::ReferenceType, tfor);
        alias_type->punct_id = PunctuatorId::Amp;
        alias_type->children.push_back(deep_copy(*alias_referent));
        NodePtr range_vd = tfor_var_decl(std::move(alias_type),
                                          range_name,
                                          std::move(range_init), tfor);
        // Register the hidden __range Variable.
        Declaration* rdecl = st.make_declaration(range_name,
                                                  DeclKind::Variable,
                                                  outer_scope,
                                                  range_vd.get());
        rdecl->location = tfor.start_loc;
        (void)rdecl;
        outer->children.push_back(std::move(range_vd));

        for (int i_iter = 0; i_iter < N; ++i_iter) {
            auto iter_block = tfor_make_node(NodeKind::Block, body);
            Scope* iter_scope = st.make_scope(ScopeKind::Block,
                                                outer_scope,
                                                iter_block.get());
            st.bind_node_scope(iter_block.get(), iter_scope);

            // `<Type> <var> = get<i>(__range);` (tuple-like) or
            // `<Type> <var> = __range[i];` (raw array). Each
            // iteration's loop var gets a fresh Declaration in
            // its own scope. The user's written Type slot
            // (children[0] of the original TemplateForStmt) is
            // copied through — `auto`, `auto&`, `const auto&`,
            // or an explicit type are all honoured per
            // [stmt.for]/iter-decl.
            NodePtr init_expr = is_array
                ? tfor_make_subscript(i_iter, range_name, body)
                : tfor_make_get_call(i_iter, range_name, body);
            NodePtr iter_vd = tfor_var_decl(deep_copy(*tfor.children[0]),
                                              var_name,
                                              std::move(init_expr), body);
            Declaration* vdecl = st.make_declaration(var_name,
                                                       DeclKind::Variable,
                                                       iter_scope,
                                                       iter_vd.get());
            vdecl->location = body.start_loc;
            (void)vdecl;
            iter_block->children.push_back(std::move(iter_vd));

            // Splice a deep-copy of the body's children into this
            // iter Block (or wrap a single non-Block body).
            if (body.kind == NodeKind::Block) {
                for (const auto& c : body.children) {
                    if (!c) continue;
                    iter_block->children.push_back(deep_copy(*c));
                }
            } else {
                iter_block->children.push_back(deep_copy(body));
            }
            outer->children.push_back(std::move(iter_block));
        }

        parent.children[idx] = std::move(outer);
        return true;
    }
};

}  // namespace

void expand_template_for_tuple_like(SymbolTable& st, Node& root) {
    tfor_counter = 0;
    TupleWalker w{st, &st.root()};
    w.visit(root);
}

}  // namespace semantics
