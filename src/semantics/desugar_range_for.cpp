#include "semantics/desugar_range_for.h"
#include "semantics/fold_constants.h"

#include "parser/ast.h"
#include "parser/literal_value.h"
#include "parser/rule_helpers.h"
#include "semantics/aggregate.h"
#include "semantics/ast_helpers.h"
#include "semantics/builtin_kinds.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/specialize.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace {

int range_for_counter = 0;

NodePtr make_node(NodeKind k, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = k;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_name_ref(std::string_view text, const Node& src) {
    auto n = make_node(NodeKind::NameRef, src);
    n->text = text;
    return n;
}

NodePtr make_block(const Node& src) {
    return make_node(NodeKind::Block, src);
}

NodePtr make_member_access(NodePtr receiver, std::string_view member,
                             const Node& src) {
    auto n = make_node(NodeKind::MemberAccess, src);
    n->punct_id = PunctuatorId::Dot;
    n->children.push_back(std::move(receiver));
    n->children.push_back(make_name_ref(member, src));
    return n;
}

NodePtr make_call(NodePtr callee, const Node& src) {
    auto n = make_node(NodeKind::CallExpr, src);
    n->children.push_back(std::move(callee));
    auto args = make_node(NodeKind::ArgList, src);
    n->children.push_back(std::move(args));
    return n;
}

NodePtr make_var_decl(NodePtr type, std::string_view name,
                        NodePtr init, const Node& src) {
    auto n = make_node(NodeKind::VarDecl, src);
    n->children.push_back(std::move(type));
    n->children.push_back(make_name_ref(name, src));
    if (init) n->children.push_back(std::move(init));
    return n;
}

NodePtr make_auto_type(const Node& src) {
    auto n = make_node(NodeKind::BuiltinType, src);
    n->keyword_id = KeywordId::Auto;
    return n;
}

// `auto&` — the range-for `__range` binding should be a
// reference per [stmt.ranged] so modifications to elements
// through iterators flow through to the user's container.
// Pre-CB-126, this didn't matter because `auto __range = m;`
// did a bit-copy that left internal pointers aliasing the
// source; after CB-126, the lowerer actually dispatches the
// user's copy ctor (which for `list` deep-copies the nodes),
// so `__range` ends up independent from `m` and per-element
// mutations are silently lost. Switching `__range`'s
// declaration to `auto&` makes the desugaring bind a
// reference instead, matching the standard's semantics.
NodePtr make_auto_ref_type(const Node& src) {
    auto inner = make_node(NodeKind::BuiltinType, src);
    inner->keyword_id = KeywordId::Auto;
    auto ref = make_node(NodeKind::ReferenceType, src);
    ref->punct_id = PunctuatorId::Amp;
    ref->children.push_back(std::move(inner));
    return ref;
}

// Build `(begin_name != end_name)` as a BinaryOp.
NodePtr make_neq(std::string_view a, std::string_view b, const Node& src) {
    auto n = make_node(NodeKind::BinaryOp, src);
    n->punct_id = PunctuatorId::NotEqual;
    n->children.push_back(make_name_ref(a, src));
    n->children.push_back(make_name_ref(b, src));
    return n;
}

// `*name` as UnaryOp(Star, NameRef).
NodePtr make_deref(std::string_view name, const Node& src) {
    auto n = make_node(NodeKind::UnaryOp, src);
    n->punct_id = PunctuatorId::Star;
    n->children.push_back(make_name_ref(name, src));
    return n;
}

// `++name` as UnaryOp(PlusPlus, NameRef).
NodePtr make_pre_inc(std::string_view name, const Node& src) {
    auto n = make_node(NodeKind::UnaryOp, src);
    n->punct_id = PunctuatorId::PlusPlus;
    n->children.push_back(make_name_ref(name, src));
    return n;
}

// Desugar a single RangeForStmt into the canonical Block. RangeForStmt
// children layout (per parser): (Type, NameRef, range-Expr, body).
NodePtr desugar(SymbolTable& st, Node& rf) {
    if (rf.children.size() < 4) return nullptr;
    int k = ++range_for_counter;
    std::string_view range_name = st.intern("__range_" + std::to_string(k));
    std::string_view it_name    = st.intern("__it_"    + std::to_string(k));
    std::string_view end_name   = st.intern("__end_"   + std::to_string(k));

    NodePtr decl_type = std::move(rf.children[0]);
    NodePtr decl_name = std::move(rf.children[1]);
    NodePtr range_expr = std::move(rf.children[2]);
    NodePtr body = std::move(rf.children[3]);

    auto out = make_block(rf);

    // auto& __range_K = <range_expr>;
    //
    // Exception: a braced-init-list range (`for (int v : {1, 2, 3})`)
    // has no object to bind a reference to — per [stmt.ranged]/1 the
    // range is a prvalue `std::initializer_list<T>` materialised from
    // the braces. `auto&` against an InitList initialiser deduces
    // nothing and lowers to a Placeholder, so declare `__range_K` by
    // value there; copying an initializer_list copies the view, which
    // is exactly the semantics the standard's `auto&&` binding gives
    // (#538).
    const bool braced_range =
        range_expr && range_expr->kind == NodeKind::InitList;
    if (braced_range) range_expr->punct_id = PunctuatorId::Assign;   // `auto&& __range = {7};`
    out->children.push_back(make_var_decl(braced_range
                                              ? make_auto_type(rf)
                                              : make_auto_ref_type(rf),
                                            range_name,
                                            std::move(range_expr), rf));

    // auto __it_K = __range_K.begin();
    out->children.push_back(make_var_decl(
        make_auto_type(rf), it_name,
        make_call(make_member_access(make_name_ref(range_name, rf),
                                       "begin", rf), rf),
        rf));

    // auto __end_K = __range_K.end();
    out->children.push_back(make_var_decl(
        make_auto_type(rf), end_name,
        make_call(make_member_access(make_name_ref(range_name, rf),
                                       "end", rf), rf),
        rf));

    // for (; __it_K != __end_K; ++__it_K) { T x = *__it_K; body; }
    //
    // The increment MUST sit in the for-header's iteration slot, not
    // at the tail of the body: `continue` inside the body jumps to
    // the loop's iteration-expression per [stmt.cont], and with the
    // increment spliced into the body it was skipped instead — the
    // iterator never advanced and the loop spun forever (#512).
    auto for_body = make_block(rf);
    // Element binding: T x = *__it_K;
    if (decl_type && decl_name
        && decl_name->kind == NodeKind::BracketGroup) {
        // #596 — structured-binding declarator (`for (auto& [x, y] :
        // r)`). Emit `Type [x, y] = *__it_K;` and let the NORMAL
        // machinery own it: this pass runs BEFORE build_scopes, so the
        // synthesized StructuredBindingDecl is indistinguishable from a
        // user-written one — build_scopes registers the binding names,
        // desugar_tuple_like_bindings rewrites tuple-like sources, and
        // lower_structured_binding_decl decomposes the rest.
        auto sbd = make_node(NodeKind::StructuredBindingDecl, rf);
        sbd->children.push_back(std::move(decl_type));
        sbd->children.push_back(std::move(decl_name));
        sbd->children.push_back(make_deref(it_name, rf));
        for_body->children.push_back(std::move(sbd));
    } else if (decl_type) {
        for_body->children.push_back(make_var_decl(std::move(decl_type),
            (decl_name && decl_name->kind == NodeKind::NameRef)
                ? decl_name->text : std::string_view{},
            make_deref(it_name, rf), rf));
    }
    // body — splice as-is (Block stays a Block).
    if (body) for_body->children.push_back(std::move(body));

    auto for_stmt = make_node(NodeKind::ForStmt, rf);
    // Empty init slot — `__range_K` / `__it_K` / `__end_K` stay
    // siblings in the enclosing Block so `rewrite_array_range_fors`
    // still finds the triple.
    for_stmt->children.push_back(make_node(NodeKind::EmptyStmt, rf));
    for_stmt->children.push_back(make_neq(it_name, end_name, rf));
    for_stmt->children.push_back(make_pre_inc(it_name, rf));
    for_stmt->children.push_back(std::move(for_body));
    out->children.push_back(std::move(for_stmt));

    return out;
}

void walk(SymbolTable& st, Node& n) {
    switch (n.kind) {
        case NodeKind::LambdaExpr:
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
            // Descend selectively into the function body so nested
            // range-for inside a function body still fires, but the
            // surrounding wrapper's own children (param lists, etc.)
            // aren't visited.
            for (auto& c : n.children) {
                if (c) walk(st, *c);
            }
            return;
        default:
            break;
    }
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        if (!n.children[i]) continue;
        Node& c = *n.children[i];
        if (c.kind == NodeKind::RangeForStmt) {
            NodePtr rep = desugar(st, c);
            if (rep) {
                n.children[i] = std::move(rep);
                // Re-process the freshly emitted Block — it can have
                // nested range-fors inside the body.
                --i;
                continue;
            }
        }
        walk(st, c);
    }
}

// ---------------------------------------------------------------
// Array half of the desugaring — runs after `build_scopes`.
// ---------------------------------------------------------------

bool has_prefix(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}

// Declared name of a VarDecl (children = Type, NameRef, [init]).
std::string_view var_decl_name(const Node& vd) {
    if (vd.kind != NodeKind::VarDecl || vd.children.size() < 2) return {};
    const Node* n = vd.children[1].get();
    return (n && n->kind == NodeKind::NameRef) ? n->text : std::string_view{};
}

// The `NameRef __range_K` inside a synthesised `__range_K.<member>()`
// initialiser, or null when `vd` isn't that shape. Used both as the
// recogniser and as the donor of an already-bound `resolved_decl`.
const Node* member_call_receiver(const Node& vd, std::string_view member) {
    if (vd.kind != NodeKind::VarDecl || vd.children.size() < 3) return nullptr;
    const Node* init = vd.children[2].get();
    if (!init || init->kind != NodeKind::CallExpr || init->children.empty()) {
        return nullptr;
    }
    const Node* callee = init->children[0].get();
    if (!callee || callee->kind != NodeKind::MemberAccess
        || callee->children.size() < 2) {
        return nullptr;
    }
    const Node* recv = callee->children[0].get();
    const Node* name = callee->children[1].get();
    if (!recv || !name || recv->kind != NodeKind::NameRef
        || name->kind != NodeKind::NameRef) {
        return nullptr;
    }
    if (name->text != member) return nullptr;
    return recv;
}

NodePtr make_int_lit(std::int64_t v, const Node& src) {
    auto n = make_node(NodeKind::IntegerLit, src);
    n->int_value = v;
    return n;
}

// Peel reference / cv wrappers and report the ArrayType underneath.
// The DECLARATION'S OWN spelling only: `array_extent` writes a
// recovered bound into what this returns, so it must never hand back
// an alias's shared target (see `range_array_type` for that).
Node* as_array_type(Node& t) {
    Node* p = &t;
    while (p && (p->kind == NodeKind::ReferenceType
                 || p->kind == NodeKind::QualifiedType)) {
        if (p->children.empty()) return nullptr;
        p = p->children[0].get();
    }
    return (p && p->kind == NodeKind::ArrayType && !p->children.empty())
               ? p : nullptr;
}

// The declaration `range_expr` names, or null. Re-looked-up rather
// than read off `range_expr.resolved_decl` — this pass runs right
// after `build_scopes` and NameRef pins are only planted later by
// the resolver.
Node* named_decl(const Node& range_expr, const SymbolTable& st,
                 const Scope* scope) {
    if (range_expr.kind != NodeKind::NameRef || !scope) return nullptr;
    LookupRequest req;
    req.path.push_back(range_expr.text);
    req.from_scope = const_cast<Scope*>(scope);
    LookupResult res = lookup_declared_before(st, req, range_expr.tu_order);   // #2612
    if (res.candidates.size() != 1 || !res.candidates[0]->ast_node) {
        return nullptr;
    }
    return const_cast<Node*>(res.candidates[0]->ast_node.get());
}

NodePtr make_add(NodePtr lhs, NodePtr rhs, const Node& src) {
    auto n = make_node(NodeKind::BinaryOp, src);
    n->punct_id = PunctuatorId::Plus;
    n->children.push_back(std::move(lhs));
    n->children.push_back(std::move(rhs));
    return n;
}

// Re-stamp a synthesised subtree with `src`'s source range, so the two
// copies of one extent expression each carry the location of the node
// they are spliced under.
void retarget_locs(Node& n, const Node& src) {
    n.start_loc = src.start_loc;
    n.end_loc = src.end_loc;
    for (auto& c : n.children) {
        if (c) retarget_locs(*c, src);
    }
}

// `sizeof(<range_name>) / sizeof(<range_name>[0])` — the element count
// of the array the range variable binds, with `donor`'s binding carried
// on both receivers (see `make_first_elem_addr`).
NodePtr make_sizeof_extent(const Node& donor, const Node& src) {
    auto whole = make_node(NodeKind::SizeofExpr, src);
    whole->keyword_id = KeywordId::Sizeof;
    auto r1 = make_name_ref(donor.text, src);
    r1->resolved_decl = donor.resolved_decl;
    whole->children.push_back(std::move(r1));
    auto elem = make_node(NodeKind::SubscriptExpr, src);
    auto r2 = make_name_ref(donor.text, src);
    r2->resolved_decl = donor.resolved_decl;
    elem->children.push_back(std::move(r2));
    elem->children.push_back(make_int_lit(0, src));
    auto one = make_node(NodeKind::SizeofExpr, src);
    one->keyword_id = KeywordId::Sizeof;
    one->children.push_back(std::move(elem));
    auto div = make_node(NodeKind::BinaryOp, src);
    div->punct_id = PunctuatorId::Slash;
    div->children.push_back(std::move(whole));
    div->children.push_back(std::move(one));
    return div;
}

// First NameRef inside `n` that a lookup pins to a pack declaration.
std::string_view find_pack_ref(const Node& n, const SymbolTable& st,
                               const Scope* scope) {
    if (n.kind == NodeKind::NameRef) {
        const Node* d = named_decl(n, st, scope);
        return (d && d->is_pack) ? n.text : std::string_view{};
    }
    for (const auto& c : n.children) {
        if (!c) continue;
        std::string_view r = find_pack_ref(*c, st, scope);
        if (!r.empty()) return r;
    }
    return {};
}

// Extent of a braced initialiser, as an expression: the plain element
// count plus one `sizeof...(pack)` term per pack expansion among the
// elements.
//
// A literal count is wrong inside an uninstantiated template — a
// `PackExpansion` element counts as ONE and the array silently gets a
// bound of 1 (#671). `sizeof...` folds to the real size during
// substitution, so both users of the extent (the declaration's own
// ArrayType and the loop's end pointer) come out right in every
// instance. Null when a pack element cannot be named — the caller then
// leaves the triple alone rather than baking a wrong bound.
NodePtr init_list_extent_expr(const Node& init, const SymbolTable& st,
                              const Scope* scope) {
    std::int64_t plain = 0;
    std::vector<std::string_view> packs;
    for (const auto& c : init.children) {
        if (!c) continue;
        if (c->kind != NodeKind::PackExpansion) { ++plain; continue; }
        if (c->children.empty() || !c->children[0]) return nullptr;
        const Node& pat = *c->children[0];
        // `xs...` — a bare NameRef pattern IS the pack by construction;
        // a wider pattern (`f(xs)...`) has to be searched.
        std::string_view nm = (pat.kind == NodeKind::NameRef)
                                  ? pat.text
                                  : find_pack_ref(pat, st, scope);
        if (nm.empty()) return nullptr;
        packs.push_back(nm);
    }
    if (packs.empty()) return make_int_lit(plain, init);
    NodePtr acc;
    for (std::string_view nm : packs) {
        auto sp = make_node(NodeKind::SizeofPack, init);
        sp->children.push_back(make_name_ref(nm, init));
        acc = acc ? make_add(std::move(acc), std::move(sp), init)
                  : std::move(sp);
    }
    if (plain > 0) {
        acc = make_add(std::move(acc), make_int_lit(plain, init), init);
    }
    return acc;
}

// `char a[] = "abc";` — the bound is the literal's code-unit count plus
// its terminating null ([dcl.init.string]/1). The decoded payload is raw
// little-endian bytes, one code unit per the TARGET's size of the
// literal's character kind (the prefix the lexer stashed on
// `keyword_id`) — the IR's `string_lit_units` reads it the same way.
NodePtr string_lit_extent(const Node& lit, const SymbolTable& st) {
    const std::size_t unit = st.target_info()
        .int_rep(ast_literals::character_kind(lit)).size;
    const std::size_t units = unit ? lit.text.size() / unit : lit.text.size();
    return make_int_lit(static_cast<std::int64_t>(units) + 1, lit);
}

bool contains_dependent_node(const Node& n) {
    if (n.is_dependent) return true;
    for (const auto& c : n.children) {
        if (c && contains_dependent_node(*c)) return true;
    }
    return false;
}

// #2599 — can ONE initializer-clause of `init` initialise less than one
// whole element of type `elem`, so that the element count is not the
// clause count? That is brace elision ([dcl.init.aggr]/16), and it needs
// an aggregate element (an array, or an aggregate class) and a clause
// that is not a braced list: `struct P { int x, y; }; P a[] = {1, 2, 3,
// 4};` has two elements. A clause the element type takes as a whole —
// a braced list, an expression of the element's own class, a string
// literal for a character-array element — is one element. True ("may")
// whenever that cannot be proven here: a dependent element type, a
// class nothing resolves, an aggregate initialised from anything else.
bool clauses_may_elide(const Node& init, const Node& elem, SymbolTable& st,
                       const Scope* scope) {
    std::vector<const Node*> unbraced;
    for (const auto& c : init.children) {
        if (!c) return true;
        if (c->kind != NodeKind::InitList) unbraced.push_back(c.get());
    }
    if (unbraced.empty()) return false;
    const Node* e = &elem;
    while (e && e->kind == NodeKind::QualifiedType && !e->children.empty()) {
        e = e->children[0].get();
    }
    if (!e || contains_dependent_node(*e)) return true;
    if (const Node* u = peel_type_alias_chain(e, st, scope, nullptr)) {
        while (u->kind == NodeKind::QualifiedType && !u->children.empty()
               && u->children[0]) {
            u = u->children[0].get();
        }
        e = u;
    }
    if (contains_dependent_node(*e)) return true;
    switch (e->kind) {
        case NodeKind::BuiltinType:
            return e->keyword_id == KeywordId::Auto
                || e->keyword_id == KeywordId::Void;
        case NodeKind::PointerType:
        case NodeKind::MemberPointerType:
            return false;
        case NodeKind::ArrayType:
            // An array element: only a string literal initialises a
            // whole (character-array) element without braces.
            for (const Node* clause : unbraced) {
                if (clause->kind != NodeKind::StringLit) return true;
            }
            return false;
        default:
            break;
    }
    // An enumeration is a scalar type.
    {
        const Declaration* d = e->resolved_decl;
        if (!d && e->kind == NodeKind::QualifiedName && !e->children.empty()
            && e->children.back()) {
            d = e->children.back()->resolved_decl;
        }
        if (d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl) {
            return false;
        }
    }
    const Declaration* cls = class_decl_for_type(*e, st, scope, nullptr);
    if (!cls && e->kind == NodeKind::TemplateId && !e->children.empty()
        && e->children[0]) {
        // No instance yet: the primary answers for every specialisation
        // only when the program declares no other (an explicit or
        // partial specialisation is a different class), or when none of
        // them is an aggregate (`std::unique_ptr<T>` and `<T[]>`).
        const Declaration* primary = class_template_primary(*e->children[0]);
        if (!primary) return true;
        bool other = false, aggregate = semantics::is_aggregate_class(primary);
        for (const auto& d : st.all_decls()) {
            if (!d || d->specialization_of != primary) continue;
            other = true;
            aggregate = aggregate || !d->ast_node || semantics::is_aggregate_class(d.get());
        }
        if (other) return aggregate;
        cls = primary;
    }
    if (!cls || !cls->ast_node) return true;
    if (!semantics::is_aggregate_class(cls)) return false;
    // An aggregate class: each unbraced clause must be an object of
    // that class itself.
    for (const Node* clause : unbraced) {
        NodePtr t = infer_type(*clause, st, scope);
        if (!t || class_decl_for_type(*t, st, scope, nullptr) != cls) {
            return true;
        }
    }
    return false;
}

// The bound `int a[][2] = {1, 2, 3}` / `P a[] = {1, 2, 3}` takes: an element
// whose braces are elided takes as many clauses as it has elements, a braced
// clause or one of the element's own class initialises it whole
// ([dcl.init.aggr]/14-16). Null when an element or a clause is not read here.
NodePtr elided_array_bound(const Node& init, const Node& elem, SymbolTable& st,
                           const Scope* scope) {
    struct Clause {
        bool braced = false, string = false;
        const Declaration* cls = nullptr;
    };
    std::vector<Clause> clauses;
    for (const auto& c : init.children) {
        if (!c || c->kind == NodeKind::PackExpansion || c->kind == NodeKind::DesignatedInit)
            return nullptr;
        Clause clause;
        clause.braced = c->kind == NodeKind::InitList;
        clause.string = c->kind == NodeKind::StringLit;
        if (!clause.braced && !clause.string) {
            const NodePtr t = infer_type(*c, st, scope);
            if (!t || contains_dependent_node(*t)) return nullptr;
            clause.cls = class_decl_for_type(*t, st, scope, nullptr);
        }
        clauses.push_back(clause);
    }
    std::size_t pos = 0;
    // One element of type `t`, spelled in `from`; false when unknown.
    const auto take = [&](auto& self, const Node* t, const Scope* from, int depth) -> bool {
        const Clause& clause = clauses[pos];
        if (clause.braced) { ++pos; return true; }
        for (int hop = 0; t && hop < 32; ++hop) {
            if (const Node* u = peel_type_alias_chain(t, st, from, nullptr)) t = u;
            if (t->kind != NodeKind::QualifiedType || t->children.empty()) break;
            t = t->children[0].get();
        }
        if (!t || depth > 32 || contains_dependent_node(*t)) return false;
        if (t->kind == NodeKind::ArrayType) {
            if (t->children.size() < 2 || !t->children[0] || !t->children[1]) return false;
            const auto extent = semantics::nttp_value(*t->children[1], st.target_info());
            if (!extent || *extent <= 0) return false;
            if (clause.string) {
                const Node* unit = ast_helpers::peel_cv(t->children[0].get());
                if (unit && unit->kind == NodeKind::BuiltinType && semantics::int_kind_of(*unit)) {
                    ++pos;
                    return true;
                }
            }
            for (std::int64_t j = 0; j < static_cast<std::int64_t>(*extent)
                                     && pos < clauses.size(); ++j)
                if (!self(self, t->children[0].get(), from, depth + 1)) return false;
            return true;
        }
        const Declaration* cls = class_decl_for_type(*t, st, from, nullptr);
        if (!cls || cls->ast_node->kind != NodeKind::ClassDecl
            || !semantics::is_aggregate_class(cls)) {
            ++pos;
            return cls || t->kind == NodeKind::BuiltinType || t->kind == NodeKind::PointerType
                || t->kind == NodeKind::MemberPointerType || t->resolved_decl;
        }
        if (clause.cls) {
            if (clause.cls != cls) return false;
            ++pos;
            return true;
        }
        if (cls->is_template || !cls->bases.empty()) return false;
        auto fields = semantics::own_data_members(cls, st);
        if (cls->ast_node->keyword_id == KeywordId::Union && fields.size() > 1) fields.resize(1);
        if (fields.empty()) return false;
        for (const Declaration* field : fields) {
            if (pos == clauses.size()) break;
            if (!field->ast_node || field->ast_node->children.empty()
                || !self(self, field->ast_node->children[0].get(), field->owning_scope, depth + 1))
                return false;
        }
        return true;
    };
    std::int64_t count = 0;
    for (; pos < clauses.size(); ++count)
        if (!take(take, &elem, scope, 0)) return nullptr;
    return make_int_lit(count, init);
}

// Element count of the array `range_expr` denotes as an expression, or
// null when it can't be established here.
//
// The bound normally sits in the ArrayType's second child. The
// `int a[] = {…}` spelling never gets one — the parser omits it and
// nothing writes it back, so only the IR lowerer recovers it, from
// the initialiser. That is too late here: `auto& __range_K` would
// then be a reference to an unbounded array, which has no IR type
// at all. So complete the declaration's own ArrayType from the
// braced initialiser ([dcl.array]/7 — the bound IS the element
// count) and use that.
//
// A bound that is not a literal (`E a[kCount]`, `int a[N]`, a member's
// `int b[N * 2]` with `N` a static member, a template's `T (&a)[K]`) is
// NOT copied: the copy would be re-looked-up where the loop is written,
// where the bound's names may not be visible at all (a class-scope
// constant, another template's parameter). The type IS an array, so
// the extent is read off the range itself — `sizeof(__range_K) /
// sizeof(__range_K[0])`, [expr.sizeof]/2 — which every instance folds
// from its own type (#2570).
NodePtr array_extent(const Node& array_ty, const Node& range_expr,
                     const Node& range_donor, SymbolTable& st,
                     const Scope* scope) {
    if (array_ty.children.size() >= 2 && array_ty.children[1]
        && array_ty.children[1]->kind == NodeKind::IntegerLit) {
        return deep_copy(*array_ty.children[1]);
    }
    if (array_ty.children.size() >= 2 && array_ty.children[1]) {
        return make_sizeof_extent(range_donor, *array_ty.children[1]);
    }
    if (array_ty.children.size() != 1) return nullptr;
    Node* decl = named_decl(range_expr, st, scope);
    if (!decl || decl->kind != NodeKind::VarDecl || decl->children.size() < 3) {
        return nullptr;
    }
    const Node* init = decl->children[2].get();
    if (!init) return nullptr;
    NodePtr extent;
    if (init->kind == NodeKind::InitList) {
        // With elided braces the clauses are not the elements.
        const Node* declared = decl->children[0] ? as_array_type(*decl->children[0]) : nullptr;
        const Node* elem = declared && !declared->children.empty()
            ? declared->children[0].get() : nullptr;
        const Node* shape = elem ? ast_helpers::peel_cv(elem) : nullptr;
        const bool pack = std::any_of(init->children.begin(), init->children.end(),
            [](const NodePtr& c) { return c && c->kind == NodeKind::PackExpansion; });
        if (shape && !pack && (shape->kind == NodeKind::ArrayType || !contains_dependent_node(*shape))
            && clauses_may_elide(*init, *elem, st, scope)) {
            extent = elided_array_bound(*init, *elem, st, scope);
            if (!extent) return make_sizeof_extent(range_donor, range_donor);
        } else {
            extent = init_list_extent_expr(*init, st, scope);
        }
    } else if (init->kind == NodeKind::StringLit) {
        extent = string_lit_extent(*init, st);
    }
    if (!extent) return nullptr;
    Node* decl_array = decl->children[0] ? as_array_type(*decl->children[0])
                                          : nullptr;
    if (!decl_array || decl_array->children.size() != 1) return nullptr;
    auto for_decl = deep_copy(*extent);
    retarget_locs(*for_decl, *decl_array);
    decl_array->children.push_back(std::move(for_decl));
    return extent;
}

// `&<range_name>[0]`, carrying `donor`'s binding on the receiver so
// the fresh NameRef is resolved like the one it replaces (this pass
// runs after `build_scopes`, which won't revisit it).
NodePtr make_first_elem_addr(const Node& donor, const Node& src) {
    auto recv = make_name_ref(donor.text, src);
    recv->resolved_decl = donor.resolved_decl;
    auto sub = make_node(NodeKind::SubscriptExpr, src);
    sub->children.push_back(std::move(recv));
    sub->children.push_back(make_int_lit(0, src));
    auto addr = make_node(NodeKind::UnaryOp, src);
    addr->punct_id = PunctuatorId::Amp;
    addr->children.push_back(std::move(sub));
    return addr;
}

// Rewrite the `__it_K` / `__end_K` initialisers of one desugared
// range-for triple when its range is a bounded array. Returns true
// when the rewrite fired.
bool rewrite_triple(SymbolTable& st, const Scope* scope, Node& range_vd,
                    Node& it_vd, Node& end_vd) {
    if (range_vd.children.size() < 3 || !range_vd.children[2]) return false;
    const Node* it_recv = member_call_receiver(it_vd, "begin");
    const Node* end_recv = member_call_receiver(end_vd, "end");
    if (!it_recv || !end_recv) return false;

    const Node& range_expr = *range_vd.children[2];
    NodePtr inferred = infer_type(range_expr, st, scope);
    if (!inferred) return false;
    const Node* array_ty = range_array_type(*inferred, st, scope, nullptr);
    if (!array_ty) return false;
    NodePtr n = array_extent(*array_ty, range_expr, *end_recv, st, scope);
    if (!n) return false;
    retarget_locs(*n, end_vd);

    // auto __it_K = &__range_K[0];
    it_vd.children[2] = make_first_elem_addr(*it_recv, it_vd);
    // auto __end_K = &__range_K[0] + N;
    auto plus = make_node(NodeKind::BinaryOp, end_vd);
    plus->punct_id = PunctuatorId::Plus;
    plus->children.push_back(make_first_elem_addr(*end_recv, end_vd));
    plus->children.push_back(std::move(n));
    end_vd.children[2] = std::move(plus);
    return true;
}

void array_walk(SymbolTable& st, Node& n, const Scope* scope) {
    const Scope* inner = scope;
    if (const Scope* s = st.scope_for(&n)) inner = s;
    for (std::size_t i = 0; i + 2 < n.children.size(); ++i) {
        Node* range_vd = n.children[i].get();
        Node* it_vd = n.children[i + 1].get();
        Node* end_vd = n.children[i + 2].get();
        if (!range_vd || !it_vd || !end_vd) continue;
        if (!has_prefix(var_decl_name(*range_vd), "__range_")) continue;
        if (!has_prefix(var_decl_name(*it_vd), "__it_")) continue;
        if (!has_prefix(var_decl_name(*end_vd), "__end_")) continue;
        rewrite_triple(st, inner, *range_vd, *it_vd, *end_vd);
    }
    for (auto& c : n.children) {
        if (c) array_walk(st, *c, inner);
    }
}

// #2599 — the bound an array of unknown bound takes from its
// initializer ([dcl.array]/3, [dcl.init.string]/1), written into the
// declaration's own ArrayType. Null when the bound is not provable here:
// no initializer, a non-braced non-string one, an empty list, a list with
// a pack expansion (a template pattern's — each instance's expanded list
// answers for itself), or a list brace elision may regroup
// (`clauses_may_elide`).
NodePtr initializer_bound(const Node& elem, const Node& init, SymbolTable& st,
                          const Scope* scope) {
    // `char a[] = "abc"` and its braced spelling `{"abc"}`
    // ([dcl.init.string]/1) — but `const char* a[] = {"abc"}` is a list
    // of ONE pointer ([dcl.init.aggr]), as the IR's `deduced_array_type`
    // reads it.
    const Node* lit = &init;
    if (init.kind == NodeKind::InitList && init.children.size() == 1
        && init.children[0] && init.children[0]->kind == NodeKind::StringLit) {
        lit = init.children[0].get();
    }
    if (lit->kind == NodeKind::StringLit) {
        const Node* e = &elem;
        if (const Node* u = peel_type_alias_chain(e, st, scope, nullptr)) e = u;
        while (e && e->kind == NodeKind::QualifiedType && !e->children.empty()) {
            e = e->children[0].get();
        }
        if (e && e->kind == NodeKind::BuiltinType
            && semantics::int_kind_of(*e)) {
            return string_lit_extent(*lit, st);
        }
        if (lit == &init) return nullptr;
    }
    if (init.kind != NodeKind::InitList || init.children.empty()) return nullptr;
    for (const auto& c : init.children) {
        if (!c || c->kind == NodeKind::PackExpansion) return nullptr;
    }
    // `T a[](x, y);`: each expression makes one element ([dcl.init.general]/16.5).
    if (init.call_arguments) return make_int_lit(static_cast<std::int64_t>(init.children.size()), init);
    // `decltype(a) v[] = {a, 3};`: whether braces are elided is the question of the type of `a`.
    const Node* spelled = ast_helpers::peel_cv(&elem);
    if (const Node* u = peel_type_alias_chain(spelled, st, scope, nullptr)) spelled = ast_helpers::peel_cv(u);
    const NodePtr denoted = spelled->kind == NodeKind::DecltypeExpr
        ? infer_decltype_type(*spelled, st, scope) : nullptr;
    const Node& element = denoted ? *denoted : elem;
    if (clauses_may_elide(init, element, st, scope)) return elided_array_bound(init, element, st, scope);
    return make_int_lit(static_cast<std::int64_t>(init.children.size()), init);
}

bool has_static_specifier(const Node& modifiers) {
    for (const auto& c : modifiers.children) {
        if (c && c->kind == NodeKind::TokenKw
            && c->keyword_id == KeywordId::Static) {
            return true;
        }
    }
    return false;
}

// The array type of the variable `decl` when it has an initializer and no bound.
Node* unbounded_array_of(const Node& decl) {
    if (decl.kind != NodeKind::VarDecl || decl.children.size() < 3
        || !decl.children[0] || !decl.children[2]) return nullptr;
    Node* arr = decl.children[0].get();
    while (arr->kind == NodeKind::QualifiedType && arr->children.size() == 1
           && arr->children[0]) {
        arr = arr->children[0].get();
    }
    return arr->kind == NodeKind::ArrayType && arr->children.size() == 1
        && arr->children[0] ? arr : nullptr;
}

// `U u = {1, 2, 39};` or `U{1, 2, 39}` with `using U = int[];`: each object has a bound of its
// own (#2665), so the array type is written in place of the name, `type`. The array type of a
// template keeps the names of the template's parameters. Null when `type` is no such name.
Node* write_out_unbounded_alias(SymbolTable& st, NodePtr& type, const Scope* scope) {
    NodePtr written = deep_copy(*type);
    NodePtr* slot = &written;
    for (int hop = 0; hop < 16; ++hop) {
        while ((*slot)->kind == NodeKind::QualifiedType && (*slot)->children.size() == 1 && (*slot)->children[0])
            slot = &(*slot)->children[0];
        const NodeKind kind = (*slot)->kind;
        if (kind != NodeKind::NameRef && kind != NodeKind::QualifiedName && kind != NodeKind::TemplateId) break;
        // `using L = T[];` of the template that `scope` is in: what `L` is depends, not which `L` it is.
        Node* const name = slot->get();
        const bool dependent = std::exchange(name->is_dependent, name->is_dependent && (!scope || kind != NodeKind::NameRef));
        const Node* const named = peel_type_alias_chain(name, st, scope, st.instance_registry());
        name->is_dependent = dependent;
        if (!named || named == name) return nullptr;
        NodePtr copy = deep_copy(*named);
        retarget_locs(*copy, **slot);
        *slot = std::move(copy);
    }
    Node* const array = slot->get();
    if (array->kind != NodeKind::ArrayType || array->children.size() != 1 || !array->children[0]) return nullptr;
    type = std::move(written);
    return array;
}

// `A a(1, 2);` with `using A = int[3];`: the parentheses hold the elements of
// an array, which the parser sees only where the brackets are written.
void read_parenthesized_elements(SymbolTable& st, const Node& type, NodePtr& init, const Scope* scope) {
    if (!rules::is_parenthesized_initializer(init.get()) || type.kind == NodeKind::BuiltinType) return;
    const Node* of = ast_helpers::peel_cv(&type);
    if (const Node* const meant = peel_type_alias_chain(of, st, scope, st.instance_registry()))
        of = ast_helpers::peel_cv(meant);
    if (of && of->kind == NodeKind::ArrayType) init = rules::list_from_parentheses(std::move(init));
}

// `member` marks a NON-STATIC data member: its type must be complete
// ([class.mem]/2 — `int m[] = {1, 2};` in a class is ill-formed), so it
// is never completed. `ancestors` is the path from the root (the root
// AST's nodes are bound to scopes, and the innermost bound ancestor is
// the declaration's scope — asked only for a declaration that needs it);
// null for a substituted instance body, which has no scopes.
void bounds_walk(SymbolTable& st, Node& n, bool member,
                 std::vector<const Node*>* ancestors) {
    const bool variable = !member && n.kind == NodeKind::VarDecl && n.children.size() >= 3 && n.children[0]
        && n.children[2];
    const bool temporary = n.kind == NodeKind::CallExpr && n.children.size() == 2 && n.children[0] && n.children[1]
        && n.children[1]->kind == NodeKind::InitList;
    if (variable || temporary) {
        const Scope* scope = nullptr;
        if (ancestors) {
            for (auto it = ancestors->rbegin();
                 !scope && it != ancestors->rend(); ++it) {
                scope = st.scope_for(*it);
            }
        }
        if (variable) read_parenthesized_elements(st, *n.children[0], n.children[2], scope);
        const Node& init = *n.children[variable ? 2 : 1];
        Node* const array = init.kind == NodeKind::InitList || init.kind == NodeKind::StringLit
            ? write_out_unbounded_alias(st, n.children[0], scope) : nullptr;
        if (temporary && array) {
            if (NodePtr bound = initializer_bound(*array->children[0], init, st, scope))
                array->children.push_back(std::move(bound));
            n.resolved_decl = nullptr;
        }
        if (variable) complete_array_bound(st, n, scope);
    }
    // `new int[]{7, 8, 9}`, whose list may be a block of tokens still.
    const std::size_t type_at = n.is_pack ? 1 : 0;   // behind the arguments of a placement
    Node* const made = n.kind == NodeKind::NewExpr && n.children.size() > type_at ? n.children[type_at].get() : nullptr;
    if (made && made->kind != NodeKind::ArrayType && n.children.size() > type_at + 1 && n.children[type_at + 1]) {
        const Scope* scope = nullptr;
        for (std::size_t i = ancestors ? ancestors->size() : 0; !scope && i-- > 0;) scope = st.scope_for((*ancestors)[i]);
        read_parenthesized_elements(st, *made, n.children[type_at + 1], scope);
    }
    const Node* const from = made ? ast_helpers::child_at(n, type_at + 1) : nullptr;
    if (from && made->kind == NodeKind::ArrayType && made->children.size() == 1
        && (from->kind == NodeKind::InitList || from->kind == NodeKind::Block)) {
        auto list = make_node(NodeKind::InitList, *from);
        for (const NodePtr& c : from->children)
            if (c && c->kind != NodeKind::TokenPunct) list->children.push_back(deep_copy(*c));
        const Scope* scope = nullptr;
        for (std::size_t i = ancestors ? ancestors->size() : 0; !scope && i-- > 0;) scope = st.scope_for((*ancestors)[i]);
        if (NodePtr bound = initializer_bound(*made->children[0], *list, st, scope)) made->children.push_back(std::move(bound));
    }
    if (ancestors) ancestors->push_back(&n);
    for (auto& c : n.children) {
        if (!c) continue;
        bool child_member = false;
        if (n.kind == NodeKind::ClassBody) {
            child_member = c->kind == NodeKind::VarDecl
                || (c->kind == NodeKind::DeclModifierList
                    && !has_static_specifier(*c));
        } else if (n.kind == NodeKind::DeclModifierList) {
            child_member = member;
        }
        bounds_walk(st, *c, child_member, ancestors);
    }
    if (ancestors) ancestors->pop_back();
}

}  // namespace

void complete_array_bound(SymbolTable& st, Node& decl, const Scope* scope) {
    Node* const arr = unbounded_array_of(decl);
    if (!arr) return;
    if (NodePtr bound = initializer_bound(*arr->children[0], *decl.children[2], st, scope)) {
        retarget_locs(*bound, *arr);
        arr->children.push_back(std::move(bound));
    }
}

void complete_array_bounds(SymbolTable& st, Node& root) {
    std::vector<const Node*> ancestors;
    bounds_walk(st, root, /*member=*/false, &ancestors);
}

// A substituted body has no scopes: the walk reads the pins the copy
// carries (`peel_type_alias_chain`, `class_decl_for_type` and
// `infer_type` all answer scope-less from them).
void complete_array_bounds_in_instance(SymbolTable& st, Node& instance_tree) {
    bounds_walk(st, instance_tree, /*member=*/false, nullptr);
}

// #2584 — see desugar_range_for.h.
const Node* range_array_type(const Node& t, SymbolTable& st,
                             const Scope* scope,
                             const InstanceRegistry* registry) {
    const Node* p = &t;
    for (int i = 0; p && i < 32; ++i) {
        if (p->kind == NodeKind::ReferenceType
            || p->kind == NodeKind::QualifiedType) {
            p = p->children.empty() ? nullptr : p->children[0].get();
            continue;
        }
        const Node* u = peel_type_alias_chain(p, st, scope, registry);
        if (!u || u == p) break;
        p = u;
    }
    return (p && p->kind == NodeKind::ArrayType && !p->children.empty())
               ? p : nullptr;
}

void desugar_range_for_loops(SymbolTable& st, Node& root) {
    range_for_counter = 0;
    walk(st, root);
}

void rewrite_array_range_fors(SymbolTable& st, Node& root) {
    array_walk(st, root, nullptr);
}

NodePtr array_range_for_init(const Node& range_ref, bool end) {
    NodePtr first = make_first_elem_addr(range_ref, range_ref);
    if (!end) return first;
    auto plus = make_node(NodeKind::BinaryOp, range_ref);
    plus->punct_id = PunctuatorId::Plus;
    plus->children.push_back(std::move(first));
    plus->children.push_back(make_sizeof_extent(range_ref, range_ref));
    return plus;
}
