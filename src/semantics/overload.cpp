// Overload resolution: the walk over the tree (`resolve_overloads`), which calls the resolver of each
// expression, and the state of the walk.
// The other files of the resolver: docs/maps/resolve.md.

#include "semantics/overload_internal.h"
#include "semantics/waiting_arm.h"

namespace overload_internal {

// Depth of enclosing TemplateDecl nodes in the current walk: a call in
// an UNINSTANTIATED template body is ranked against arguments that do
// not exist yet, so the verdict never fires there.
thread_local int g_template_body_depth = 0;

namespace {

// Template heads around the node the walk stands at, in the tree it walks: the body of an
// instance starts at none, also when a pick inside a template makes that instance.
thread_local int g_pattern_depth = 0;

// A walk of `ResolveScope::Unsettled` passes over the functions in which the last walk
// left nothing open and which nobody has changed since. `g_open_sites` counts what may get
// another answer later: a call without a function or with a primary template, an operator
// that may have a class operand, a variable whose type is still to be deduced.
thread_local bool g_unsettled_only = false;
thread_local int g_function_depth = 0;
thread_local std::size_t g_open_sites = 0;

}  // namespace

// Failed deduction inside a requirement is a requirement failure, not a
// diagnostic at its enclosing declaration.
thread_local int g_requirement_depth = 0;
thread_local int g_decltype_depth = 0;
// c2-r2 — depth of instance-body walks (`resolve_one_instance_tree`, the
// ONE funnel every materialised instance is resolved through). An
// instance body is a copy of the pattern and carries the DEFINITION's
// `tu_order`; the ADL half of an operator's candidate set there is the
// point-of-instantiation lookup ([temp.dep.candidate]), so
// `resolve_operator` exempts it from the point-of-declaration rule.
thread_local int g_instance_body_depth = 0;
// The translation unit that `n` was written in, where its place is the one that counts: no pattern
// and no instance.
std::uint32_t unit_of_written(const Node& n) {
    return g_instance_body_depth == 0 && g_template_body_depth == 0 ? n.tu_index : 0;
}

thread_local int resolve_overloads_change_count = 0;

namespace {

// time2 — per-walk census under CPPLET_DBG_CHAIN: how many binary
// operators were decided built-in without lookup (`builtin`,
// `operand_provably_non_class`).
thread_local int g_builtin_binops = 0;

// #782 — [over.match.oper]/2-3: the comma is an overloadable binary
// operator. When an operand has class or enumeration type, a member
// `operator,` of the left operand and the non-member ones found by
// unqualified lookup + ADL are candidates, and the built-in comma
// ([expr.comma]) is what runs only when none of them is viable. The
// parser folds `a, b, c` FLAT (one CommaExpr, N operands) while the
// operator is left-associative, `(a, b), c`, so this arm left-folds
// the operands and asks the ONE operator resolver, `resolve_operator`,
// about each pair — the same call a BinaryOp makes, never a second
// candidate collection. A pair a user candidate wins becomes a
// TWO-operand CommaExpr pinned to that `operator,`
// (`value_category::is_overloaded_comma`); consecutive pairs the
// built-in comma keeps stay one flat group. So `a, b, c` with a user
// comma on the first pair only is `CommaExpr(CommaExpr[op,](a, b), c)`,
// and on the second pair only `CommaExpr[op,](CommaExpr(a, b), c)`.
// Nothing is rebuilt when no pair dispatches: the node keeps its
// children exactly as parsed.
//
// A built-in left group's type and value category ARE its last
// operand's ([expr.comma]/1), so that operand stands in for the group
// as the pair's left argument; a dispatched left pair answers for
// itself through its pin. The operands are sequenced left-to-right in
// both readings ([over.match.oper]/2 since P0145), which is the order
// the lowered call evaluates its arguments in.
void resolve_comma_operators(SymbolTable& st, InstanceRegistry& registry,
                             Diagnostics& diagnostics, Node& node,
                             Scope* here) {
    constexpr std::string_view kComma = "operator,";
    // A pair dispatched on an earlier round re-resolves exactly as a
    // BinaryOp does.
    if (value_category::is_overloaded_comma(node)) {
        std::vector<const Node*> args = {
            node.children[0].get(), node.children[1].get()
        };
        resolve_operator(st, registry, diagnostics, node, here, args,
                          kComma);
        return;
    }
    if (node.children.size() < 2) return;
    for (const auto& c : node.children) {
        if (!c) return;
    }
    auto pair_pick = [&](const Node& lhs,
                         const Node& rhs) -> const Declaration* {
        // [over.match.oper]/1 — with no operand of class or enumeration
        // type the built-in comma is the only reading; skip the lookup.
        if (!operand_is_class_typed(lhs, st, here, &registry)
            && !operand_is_class_typed(rhs, st, here, &registry)) {
            return nullptr;
        }
        Node probe;
        probe.kind = NodeKind::CommaExpr;
        probe.start_loc = node.start_loc;
        probe.end_loc = node.end_loc;
        probe.tu_order = node.tu_order;
        probe.in_instance = node.in_instance;
        std::vector<const Node*> args = {&lhs, &rhs};
        resolve_operator(st, registry, diagnostics, probe, here, args,
                          kComma);
        return value_category::names_comma_operator(probe.resolved_decl)
                   ? probe.resolved_decl : nullptr;
    };
    // A first pass: which is the FIRST pair that dispatches? Only then
    // is the flat node rebuilt. Until a pair has dispatched, pair i's
    // left operand is the built-in group of operands 0..i-1, whose
    // stand-in is operand i-1. Each pair is asked once: the rebuild
    // below reuses this verdict and asks only the pairs after it.
    std::size_t first = 0;
    const Declaration* first_pick = nullptr;
    for (std::size_t i = 1; i < node.children.size(); ++i) {
        first_pick = pair_pick(*node.children[i - 1], *node.children[i]);
        if (first_pick) {
            first = i;
            break;
        }
    }
    if (!first_pick) return;
    auto make_comma = [&](std::vector<NodePtr> kids,
                          const Declaration* pin) -> NodePtr {
        auto c = std::make_unique<Node>();
        c->kind = NodeKind::CommaExpr;
        c->start_loc = kids.front()->start_loc;
        c->end_loc = kids.back()->end_loc;
        c->tu_order = node.tu_order;
        c->in_instance = node.in_instance;
        c->resolved_decl = pin;
        for (auto& k : kids) c->children.push_back(std::move(k));
        return c;
    };
    std::vector<NodePtr> operands;
    for (auto& c : node.children) operands.push_back(std::move(c));
    node.children.clear();
    bump_named_node_epoch();   // #3296 — the operands are detached
    std::vector<NodePtr> group;  // the current left operand, built-in
    group.push_back(std::move(operands[0]));
    bool dispatched = false;
    for (std::size_t i = 1; i < operands.size(); ++i) {
        const Declaration* pick =
            i < first ? nullptr
            : i == first ? first_pick
            : pair_pick(*group.back(), *operands[i]);
        if (!pick) {
            group.push_back(std::move(operands[i]));
            continue;
        }
        std::vector<NodePtr> pair;
        pair.push_back(group.size() == 1
                           ? std::move(group.front())
                           : make_comma(std::move(group), nullptr));
        pair.push_back(std::move(operands[i]));
        group.clear();
        group.push_back(make_comma(std::move(pair), pick));
        dispatched = true;
    }
    if (group.size() == 1 && value_category::is_overloaded_comma(*group[0])) {
        // The whole expression is one dispatched pair: the node itself
        // becomes it (its kind, and so its parent's kind cache, stays).
        Node& p = *group[0];
        node.resolved_decl = p.resolved_decl;
        node.is_reversed_operands = false;
        std::vector<NodePtr> kids;
        for (auto& k : p.children) kids.push_back(std::move(k));
        for (auto& k : kids) node.children.push_back(std::move(k));
    } else {
        for (auto& k : group) node.children.push_back(std::move(k));
    }
    bump_named_node_epoch();   // #3296 — and attached again
    if (dispatched) ++resolve_overloads_change_count;
}

}  // namespace

// time2 — [over.match.oper]/1: "If no operand of an operator in an
// expression has a type that is a class or an enumeration, the operator
// is assumed to be a built-in operator", so there is nothing to look up
// or rank. The profile of src/compiler.cpp put ~1.4 s of every ~2.4 s
// resolve round on binary operators whose operands are integers or
// pointers (24 K of the 28 K sites a round that end unpinned), each
// ranked against every visible user `operator@` in every round. ONE-
// SIDED: only a type we can SEE is a fundamental (never the `auto`
// placeholder), a pointer, or `decltype(sizeof …)` — how std/ spells
// `size_t` ([expr.sizeof]/6) — through ref / cv wrappers and alias
// chains answers yes; an unknown type, a name, a template-id or an
// array keeps the full resolution.
bool operand_provably_non_class(const Node& expr, SymbolTable& st,
                                const Scope* scope,
                                const InstanceRegistry* registry) {
    NodePtr hold;
    const Node* p = infer_type_memo(expr, st, scope, registry, hold);
    for (int hops = 0; p && hops < 8; ++hops) {
        if (p->kind == NodeKind::ReferenceType
            || p->kind == NodeKind::QualifiedType) {
            if (p->children.empty() || !p->children[0]) return false;
            p = p->children[0].get();
            continue;
        }
        // A `using` / `typedef` to a fundamental (`uint32_t`) is that
        // fundamental; an alias to a class peels to nothing (nullptr).
        if (p->kind == NodeKind::NameRef) {
            if (const Node* q = canonical::peel_alias_target(*p)) {
                p = q;
                continue;
            }
        }
        break;
    }
    if (!p) return false;
    if (p->kind == NodeKind::PointerType) return true;
    if (p->kind == NodeKind::DecltypeExpr && p->children.size() == 1
        && p->children[0]
        && (p->children[0]->kind == NodeKind::SizeofExpr
            || p->children[0]->kind == NodeKind::SizeofType
            || p->children[0]->kind == NodeKind::SizeofPack)) {
        return true;
    }
    return p->kind == NodeKind::BuiltinType
           && p->keyword_id != KeywordId::Auto;
}

namespace {

// #1940 — [over.call.object]/1 for a call whose postfix-expression is
// an EXPRESSION of class type rather than a name: a class prvalue
// (`Less{}(1, 2)`, `Less()(1, 2)`, `Cmp<int>{}(a, b)`,
// `std::less<int*>{}(p, q)`), a call result (`make()(2)`), a
// parenthesised object. The call is a call of the class's
// `operator()`, picked from the SAME candidate set the named-object
// call `l(1, 2)` uses (`collect_call_operators_of_type`, the core of
// `collect_object_call_operators`) by the same picker, and the
// CallExpr is pinned to the pick — so `infer_type` reads the
// operator's return type. Before this the CallExpr inherited the
// CALLEE's own pin: the CLASS for a functional cast / braced
// temporary, so `Less{}(1, 2)` had the type `Less` instead of `bool`
// and every deduction from it (the #776 converting-ctor-template
// rescue of `v = Less{}(1, 2)`) deduced the wrong type. Answers
// whether the callee had a class type with a call operator; a
// callee that is not such an object keeps the caller's old path.
static bool resolve_object_expression_call(SymbolTable& st,
                                           InstanceRegistry& registry,
                                           Diagnostics& diagnostics,
                                           Node& node, const Node& callee,
                                           Scope* scope,
                                           const Node& args) {
    const DecltypeAnswersKept one_question;
    NodePtr hold;
    const Node* t = infer_type_memo(callee, st, scope, &registry, hold);
    if (!t) return false;
    t = &strip_cv_ref(*t);
    if (t->kind != NodeKind::NameRef && t->kind != NodeKind::TemplateId
        && t->kind != NodeKind::QualifiedName) {
        return false;
    }
    std::vector<const Declaration*> functions;
    if (!collect_call_operators_of_type(st, t, scope, &registry,
                                        functions)) {
        return false;
    }
    std::vector<const Node*> args_v;
    if (args.kind == NodeKind::ArgList) {
        for (const auto& c : args.children) args_v.push_back(c.get());
    }
    // The registry, like `call_operator_for_object_call`: constraint
    // ranking of a class-template functor's `operator()` pair reads
    // the filed instance (#1940 r2 — the two routes rank alike).
    ObjectArg object;
    const bool object_known = expression_object_arg(callee, scope, object, &st);
    PickResult pick = pick_best(functions, args_v, st, scope, nullptr,
                                &registry, nullptr, object_known ? &object : nullptr);
    const Declaration* outer = pick.template_decl
        ? outer_class_instance_of_type(st, registry, t, scope)
        : nullptr;
    const Declaration* picked = outer
        ? materialise_pick_with_outer(pick, outer, st, registry,
                                      diagnostics, scope)
        : materialise_pick(pick, st, registry, diagnostics, scope);
    if (picked) node.resolved_decl = picked;
    return true;
}

// #2194 — [over.ref]: a class arrow is an ordinary operator-> call
// followed by another arrow. Keep that call in the owned AST so the SAME
// member picker, return-type inference and lowering carry cv/category at
// every hop. Moving the receiver preserves exactly one evaluation. Consume
// known hops here; a finite chain must not spend one global resolve round
// per hop. Unknown returns wait for the next inference/instantiation round.
void resolve_arrow_receiver(SymbolTable& st, InstanceRegistry& registry,
                            Diagnostics& diagnostics, Node& access, Scope* scope) {
    if (g_template_body_depth || g_requirement_depth
        || access.arrow_chain_error != ArrowChainError::None) return;
    // `w->operator=(y)` is written `*w = y`.
    const bool of_named_assign = access.kind == NodeKind::UnaryOp && access.is_named_assign;
    if (of_named_assign ? access.children.size() != 1 || !access.children[0]
                        : access.kind != NodeKind::MemberAccess
                            || access.punct_id != PunctuatorId::Arrow
                            || access.children.size() != 2 || !access.children[0]
                            || !access.children[1]) return;
    std::unordered_set<const Declaration*> selected;
    std::size_t hops = 0;
    const Node* previous = access.children[0].get();
    while (previous && previous->kind == NodeKind::CallExpr
           && previous->children.size() == 2 && previous->children[0]) {
        const Node& member = *previous->children[0];
        if (member.kind != NodeKind::MemberAccess
            || member.punct_id != PunctuatorId::Dot
            || member.children.size() != 2 || !member.children[0]
            || !member.children[1] || member.children[1]->text != "operator->") break;
        if (previous->resolved_decl) selected.insert(previous->resolved_decl);
        ++hops;
        previous = member.children[0].get();
    }
    auto fail = [&](ArrowChainError error) {
        access.arrow_chain_error = error;
        ++resolve_overloads_change_count;
    };
    auto make = [&](NodeKind kind) {
        auto result = std::make_unique<Node>();
        result->kind = kind;
        result->start_loc = access.start_loc;
        result->end_loc = access.end_loc;
        result->tu_order = access.tu_order;
        result->tu_index = access.tu_index;
        return result;
    };
    for (;;) {
        NodePtr type = infer_operand_type(*access.children[0], st, scope, &registry);
        if (!type || tree_has_dependent_name_ref(*type)) return;
        const Node& object = strip_cv_ref(*type);
        if (object.kind == NodeKind::PointerType
            || !class_decl_for_type(object, st, scope, &registry)) return;
        // Growing template-specialization chains need a resource bound even
        // when every selected declaration is different.
        if (hops >= 1024) {
            fail(ArrowChainError::Limit);
            return;
        }
        auto name = make(NodeKind::NameRef);
        name->text = "operator->";
        auto member = make(NodeKind::MemberAccess);
        member->punct_id = PunctuatorId::Dot;
        member->children.push_back(std::move(access.children[0]));
        member->children.push_back(std::move(name));
        auto call = make(NodeKind::CallExpr);
        call->children.push_back(std::move(member));
        call->children.push_back(make(NodeKind::ArgList));
        access.children[0] = std::move(call);
        access.resolved_decl = nullptr;
        if (!of_named_assign) access.children[1]->resolved_decl = nullptr;
        Node& hop = *access.children[0];
        resolve_member_call(st, registry, diagnostics, *hop.children[0], scope,
                            *hop.children[1]);
        hop.resolved_decl = hop.children[0]->children[1]->resolved_decl;
        ++resolve_overloads_change_count;
        ++hops;
        if (!hop.resolved_decl) return;
        if (!selected.insert(hop.resolved_decl).second) {
            fail(ArrowChainError::Cycle);
            return;
        }
    }
}

// #2235 review — a closure class written inside a template: its scope
// chain, or the `lambda_enclosing` edge back to the block the lambda was
// written in, reaches a template's parameter scope.
bool closure_inside_template(const Scope* s) {
    for (; s; s = s->parent) {
        if (s->kind == ScopeKind::TemplateParams) return true;
        if (s->lambda_enclosing && closure_inside_template(s->lambda_enclosing)) {
            return true;
        }
    }
    return false;
}

// #1931 — [stmt.ranged]/1.3 (as amended by P0962R1, a DR).
// `desugar_range_for` (which runs before any type is known) always
// spells the begin/end of a class range as the member calls
// `__range_K.begin()` / `__range_K.end()`. Once the range's class is
// proven, the standard picks between the two forms:
//   * class member access lookup finds a member NAMED `begin` AND one
//     named `end` (any kind, viable or not, own or inherited) → the
//     member calls stand;
//   * otherwise — neither, or only one of the two (a data member
//     `int begin;` alone included) → `begin(__range_K)` /
//     `end(__range_K)`, looked up by ADL ONLY (associated namespaces
//     and classes; ordinary unqualified lookup does not take part —
//     `is_adl_only`).
// Arrays never reach here (`rewrite_array_range_fors` turned them into
// pointer arithmetic). `name` receives `begin` / `end` for a synthesized
// range-for call, and the receiver must be the `__range_` variable the
// desugar declared (a reserved identifier, the recogniser
// `rewrite_array_range_fors` already uses).
bool range_for_member_call(const Node& call, std::string_view& name) {
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2) {
        return false;
    }
    const Node* callee = call.children[0].get();
    const Node* args = call.children[1].get();
    if (!callee || !args || callee->kind != NodeKind::MemberAccess
        || callee->punct_id != PunctuatorId::Dot
        || callee->children.size() != 2
        || args->kind != NodeKind::ArgList || !args->children.empty()) {
        return false;
    }
    const Node* recv = callee->children[0].get();
    const Node* mem = callee->children[1].get();
    if (!recv || !mem || recv->kind != NodeKind::NameRef
        || mem->kind != NodeKind::NameRef) {
        return false;
    }
    if (recv->text.substr(0, 8) != "__range_") return false;
    if (mem->text != "begin" && mem->text != "end") return false;
    name = mem->text;
    return true;
}

// The range-for call `rewrite_range_for_to_adl` rewrote during the
// current visit of its CallExpr; read (and cleared) by the enclosing
// `auto __it_K` / `auto __end_K` VarDecl, visited right after it.
thread_local const Node* g_range_for_rewritten_call = nullptr;

// #1931 — the synthesized `auto __it_K = …` / `auto __end_K = …` whose
// initialiser was just rewritten may already carry a type deduced from
// the MEMBER form (a resolve_auto round can run between the desugar and
// the round that proves the class): `int begin;` beside free begin/end
// stamped `int __it_K`. Re-open the slot to a bare `auto` so the next
// resolve_auto round deduces it from the ADL call.
void reopen_range_for_auto_slot(Node& vd) {
    if (vd.kind != NodeKind::VarDecl || vd.children.size() < 3) return;
    if (!g_range_for_rewritten_call
        || vd.children[2].get() != g_range_for_rewritten_call) {
        return;
    }
    g_range_for_rewritten_call = nullptr;
    Node* nm = vd.children[1].get();
    if (!nm || nm->kind != NodeKind::NameRef
        || (nm->text.substr(0, 5) != "__it_"
            && nm->text.substr(0, 6) != "__end_")) {
        return;
    }
    Node* ty = vd.children[0].get();
    if (!ty || (ty->kind == NodeKind::BuiltinType
                && ty->keyword_id == KeywordId::Auto)) {
        return;
    }
    auto fresh = std::make_unique<Node>();
    fresh->kind = NodeKind::BuiltinType;
    fresh->keyword_id = KeywordId::Auto;
    fresh->start_loc = ty->start_loc;
    fresh->end_loc = ty->end_loc;
    fresh->tu_order = ty->tu_order;
    fresh->tu_index = ty->tu_index;
    vd.children[0] = std::move(fresh);
}

enum class MemberNamed { No, Yes, Unknown };

// Does the class whose member scope is `class_scope` have a member named
// `name` ([stmt.ranged]/1.3 "class member access lookup finds at least
// one declaration")? `Unknown` when the base walk cannot decide (a
// dependent or unresolved base) or is ambiguous.
MemberNamed class_member_named(const Scope* class_scope,
                               std::string_view name) {
    std::vector<Declaration*> found;
    class_own_member_set(class_scope, name, found);
    if (!found.empty()) return MemberNamed::Yes;
    const Declaration* cls = class_scope->owning_decl;
    if (!cls || cls->bases.empty()) return MemberNamed::No;
    bool ambiguous = false;
    bool undecided = false;
    collect_class_base_members(cls, name, found, ambiguous, &undecided);
    if (ambiguous || undecided) return MemberNamed::Unknown;
    return found.empty() ? MemberNamed::No : MemberNamed::Yes;
}

// Is `class_scope` a class nested (at any depth) inside a class template
// — its primary, an instance, or a specialization? Then its member set
// is NOT authoritative: an explicit specialization of the member class
// (`template<> struct O<int>::In { … begin() … };`) can declare other
// members, and cpplet does not yet apply one to the instance (#2162).
// Reading the primary's set there turned a loud "method not found" into
// a silent call of the free `begin`, so such a class is never proven.
bool nested_in_class_template(const Scope* class_scope) {
    for (const Scope* q = class_scope ? class_scope->parent : nullptr; q;
         q = q->parent) {
        if (q->kind == ScopeKind::TemplateParams) return true;
        if (q->kind != ScopeKind::Class) continue;
        const Declaration* d = q->owning_decl;
        if (d && (d->is_template || d->is_specialization
                  || d->specialization_of)) {
            return true;
        }
    }
    return false;
}

// The class scope of a range-for receiver proven from the receiver's
// TYPE PIN rather than by name: `auto r = ns::make();` deduces a bare
// `R` pinned where `make` was declared, a name that is not visible from
// the loop (no `using ns::R;`), so `resolve_member_call`'s by-name
// lookup from the use site bails before it reports a class. A pinned
// non-template class Declaration IS the identity of the type (the
// #1367 / #1136 argument), and an alias pin is followed through its
// target's pin; a template-id (and any unpinned hop) is left to
// `resolve_member_call`, which reads the INSTANCE scope.
const Scope* range_class_from_type_pin(SymbolTable& st,
                                       InstanceRegistry& registry,
                                       const Node& recv, Scope* scope) {
    NodePtr t = infer_operand_type(recv, st, scope, &registry);
    if (!t) return nullptr;
    const Node* base = &strip_cv_ref(*t);
    const Declaration* pin = nullptr;
    // A pinned alias (`using RA = ns::R;` / `typedef ns::R RT;`) is
    // followed through its own target's pin, bounded; an unpinned hop
    // gives up.
    for (int hop = 0; hop < 8; ++hop) {
        pin = base->resolved_decl;
        if (base->kind == NodeKind::QualifiedName) {
            if (!pin && !base->children.empty() && base->children.back()) {
                pin = base->children.back()->resolved_decl;
            }
        } else if (base->kind != NodeKind::NameRef) {
            return nullptr;
        }
        if (!pin || pin->kind != DeclKind::Type || pin->introduced_scope
            || !pin->ast_node) {
            break;
        }
        const Node* tgt = ast_helpers::alias_target_of(*pin->ast_node);
        if (!tgt) return nullptr;
        base = &strip_cv_ref(*tgt);
    }
    if (!pin || pin->kind != DeclKind::Type || pin->is_template
        || !pin->introduced_scope
        || pin->introduced_scope->kind != ScopeKind::Class) {
        return nullptr;
    }
    return pin->introduced_scope;
}

// Rewrite `__range_K.<name>()` into the ADL-only `<name>(__range_K)`
// unless the receiver class has members named both `begin` and `end`.
// Refuses — leaving the member call, and with it the IR's loud "method
// not found" or the member it already pinned — when either answer is
// undecidable, when the class sits inside a class template, and when
// ADL finds no function of that name at all, so a range with no begin
// anywhere is diagnosed where it always was.
bool rewrite_range_for_to_adl(SymbolTable& st, InstanceRegistry& registry,
                              Node& call, const Scope* class_scope,
                              Scope* scope) {
    if (!class_scope || nested_in_class_template(class_scope)) return false;
    const MemberNamed b = class_member_named(class_scope, "begin");
    const MemberNamed e = class_member_named(class_scope, "end");
    if (b == MemberNamed::Unknown || e == MemberNamed::Unknown) return false;
    if (b == MemberNamed::Yes && e == MemberNamed::Yes) return false;
    Node& access = *call.children[0];
    const std::string_view name = access.children[1]->text;
    {
        std::vector<const Node*> args_v{access.children[0].get()};
        auto assoc = associated_entities(args_v, st, scope, &registry);
        if (adl_lookup_functions(name, assoc.namespaces, assoc.classes, scope)
                .empty()) {
            return false;
        }
    }
    g_range_for_rewritten_call = &call;
    NodePtr fn = std::move(access.children[1]);
    fn->resolved_decl = nullptr;
    fn->is_adl_only = true;
    NodePtr recv = std::move(access.children[0]);
    call.children[1]->children.push_back(std::move(recv));
    call.children[0] = std::move(fn);
    call.resolved_decl = nullptr;
    return true;
}

// #2570 — [stmt.ranged]/1.3's array case, decided from the range's TYPE.
// `rewrite_array_range_fors` (PRE segment) rewrites every range whose
// type it can already see; a member array of a class-template instance,
// or one reached through a dependent receiver, only gets a type here, so
// the member call `__range_K.begin()` / `.end()` is rewritten IN PLACE
// into `array_range_for_init` once the receiver's type, references and
// cv peeled, is a bounded array. `g_range_for_rewritten_call` re-opens an
// `auto` slot already deduced from the member form, as #1931 does.
bool rewrite_range_for_to_array(SymbolTable& st, InstanceRegistry& registry,
                                Node& call, Scope* scope,
                                std::string_view name) {
    const Node* recv = call.children[0]->children[0].get();
    if (!recv || !recv->resolved_decl) return false;
    NodePtr t = infer_operand_type(*recv, st, scope, &registry);
    if (!t) return false;
    // #2584 — through aliases too: a member `A m;` with `using A =
    // int[3]` a CLASS-scope alias infers as the bare name `A`, which
    // the PRE-segment pass cannot look up from the loop's scope.
    const Node* base = range_array_type(*t, st, scope, &registry);
    if (!base || base->children.size() < 2 || !base->children[1]) {
        return false;
    }
    NodePtr rep = array_range_for_init(*recv, name == "end");
    copy_node_payload(call, *rep);
    call.children = std::move(rep->children);
    call.resolved_decl = nullptr;
    g_range_for_rewritten_call = &call;
    return true;
}

// The functions that the callee `n` names, without those in its object.
void collect_pins_of_callee(Node& n, std::vector<std::pair<Node*, const Declaration*>>& out) {
    out.emplace_back(&n, n.resolved_decl);
    for (std::size_t i = n.kind == NodeKind::MemberAccess ? 1 : 0; i < n.children.size(); ++i)
        if (n.children[i] && n.children[i]->kind != NodeKind::TemplateArgList) collect_pins_of_callee(*n.children[i], out);
}

// Is `n` an operator of a template with an operand whose type depends on the parameters?
// Which function it calls is a question for the instance ([temp.dep.candidate]/1).
bool waits_for_instantiation(const Node& n) {
    if (g_pattern_depth == 0) return false;
    if (n.kind != NodeKind::BinaryOp && n.kind != NodeKind::UnaryOp && n.kind != NodeKind::PostfixUnaryOp
        && n.kind != NodeKind::SubscriptExpr) return false;
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && expr_is_dependent_in_pattern(*c); });
}

void walk(SymbolTable& st, InstanceRegistry& registry, Diagnostics& diagnostics, Node& node, Scope* current);

void walk_node(SymbolTable& st,
               InstanceRegistry& registry,
               Diagnostics& diagnostics,
               Node& node, Scope* current) {
    Scope* here = current;
    if (Scope* s = st.scope_for(&node)) here = s;

    // Post-order: resolve children first so chained operators
    // (`a << b << c`) and nested calls have inner `resolved_decl`
    // available when `infer_type` queries the outer's operands.
    //
    // #1394 — a `TemplateDecl` wrapper means everything below it is a
    // PRIMARY body: its calls are ranked against parameters that have
    // no arguments yet, so the viability verdict must stay silent
    // there. Instance bodies are separate trees in the registry and
    // carry no such wrapper, but they are not judged either — their
    // walk runs with recording DISARMED (`resolve_one_instance_tree`,
    // eager instantiation vs [temp.inst]/3, #1398).
    const bool tpl_wrapper = (node.kind == NodeKind::TemplateDecl);
    if (tpl_wrapper) ++g_template_body_depth, ++g_pattern_depth;
    const bool decltype_operand = node.kind == NodeKind::DecltypeExpr;
    if (decltype_operand) ++g_decltype_depth;
    const bool requirement = node.kind == NodeKind::RequiresExpr;
    if (requirement) ++g_requirement_depth;
    const bool mute = node.kind == NodeKind::LambdaExpr
        || (node.kind == NodeKind::ClassDecl
            && node.lambda_pointer_conversion
                   != LambdaPointerConversion::NotClosure
            && closure_inside_template(here));
    if (mute) ++g_verdict_mute_depth;
    if ((node.kind == NodeKind::CoAwaitExpr || node.kind == NodeKind::CoYieldExpr
         || node.kind == NodeKind::CoReturnStmt)
        && g_template_body_depth == 0 && call_template_promise_member(st, node, here))
        ++resolve_overloads_change_count;
    const std::size_t waits = semantics::waiting_arm(node);
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        if (i == 0 || i != waits) walk(st, registry, diagnostics, *node.children[i], here);
    }
    resolve_arrow_receiver(st, registry, diagnostics, node, here);
    if (tpl_wrapper) --g_template_body_depth, --g_pattern_depth;
    if (requirement) --g_requirement_depth;
    if (decltype_operand) --g_decltype_depth;
    if (mute) --g_verdict_mute_depth;

    // Address-taking and target-free expression contexts can identify a
    // redeclared ordinary function before auto/decltype inference runs.
    if ((node.kind == NodeKind::UnaryOp && node.punct_id == PunctuatorId::Amp)
        || node.kind == NodeKind::ReturnStmt || node.kind == NodeKind::DecltypeExpr) {
        if (node.children.size() == 1 && node.children[0])
            pin_single_non_template_function(st, *node.children[0], here);
    }

    // UDLs: any literal kind may carry a `ud_suffix`.
    if (!node.ud_suffix.empty()
        && (node.kind == NodeKind::IntegerLit
            || node.kind == NodeKind::FloatLit
            || node.kind == NodeKind::StringLit
            || node.kind == NodeKind::CharLit)) {
        const Declaration* before = node.resolved_decl;
        resolve_udl(st, registry, diagnostics, node, here);
        // #2214: the lexer formerly rejected every overflowing integer.
        // Only a proven raw/pack protocol may defer that lexical failure;
        // it cannot disappear in an unused template or a requires expression.
        if (node.literal_magnitude_overflow && g_record_unviable) {
            const char* error = numeric_literal_operator_error(node, st, here);
            if (error || !node.resolved_decl) {
                UnviableCall record;
                record.loc.line = static_cast<std::uint32_t>(node.start_loc.line);
                record.loc.column = static_cast<std::uint32_t>(node.start_loc.column);
                record.message = error ? error
                    : "integer user-defined literal requires a raw or template literal operator";
                g_unviable_calls.push_back(std::move(record));
            }
        }
        // #2207: this pin can be the only progress that makes a pending
        // auto initializer inferable. Keep the next auto hop reachable.
        if (!before && node.resolved_decl) ++resolve_overloads_change_count;
    }

    // `&f<int>`, wherever it stands (an operand of `decltype`, a returned
    // expression): the specialisation it identifies ([temp.arg.explicit]/4).
    if (node.kind == NodeKind::UnaryOp && node.punct_id == PunctuatorId::Amp
        && node.children.size() == 1 && node.children[0]
        && node.children[0]->kind == NodeKind::TemplateId) {
        pin_single_specialization(st, registry, diagnostics, node, here,
                                  /*allow_empty_pack=*/false);
    }
    // `auto p = &f<int>;` / `auto p = f<int>;` have no other target.
    if (node.kind == NodeKind::VarDecl && node.children.size() >= 3
        && node.children[0] && node.children[2]
        && declares_placeholder_type(*node.children[0])) {
        pin_single_specialization(st, registry, diagnostics, *node.children[2],
                                  here, /*allow_empty_pack=*/true);
    }
    // So is the initialiser of a declaration, `D d(f<long>);`, `D d = f<long>;`,
    // and a clause of a list or of a mem-initializer; the operand of
    // `decltype(f<long>)`, and that of an operator, `os << endl<char>`, an argument as well.
    if (node.kind == NodeKind::InitList || node.kind == NodeKind::ArgList || node.kind == NodeKind::DecltypeExpr
        || node.kind == NodeKind::BinaryOp
        || node.kind == NodeKind::ParenExpr || node.kind == NodeKind::VarDecl) {
        for (std::size_t i = node.kind == NodeKind::VarDecl ? 2 : 0; i < node.children.size(); ++i)
            if (node.children[i] && node.children[i]->kind == NodeKind::TemplateId)
                pin_single_specialization(st, registry, diagnostics, *node.children[i], here,
                                          /*allow_empty_pack=*/false);
    }
    // w73 — an argument template-id that identifies ONE specialisation
    // has that specialisation's type before the call is ranked.
    if (node.kind == NodeKind::CallExpr && node.children.size() >= 2
        && node.children[1]
        && node.children[1]->kind == NodeKind::ArgList) {
        for (auto& a : node.children[1]->children) {
            if (a) {
                pin_single_specialization(st, registry, diagnostics, *a,
                                          here, /*allow_empty_pack=*/false);
            }
        }
    }
    if (node.kind == NodeKind::CallExpr && node.children.size() == 2
        && node.children[0]
        && node.children[0]->kind == NodeKind::MemberAccess) {
        std::string_view array_fn;
        if (range_for_member_call(node, array_fn)
            && rewrite_range_for_to_array(st, registry, node, here,
                                          array_fn)) {
            ++resolve_overloads_change_count;
        }
    }
    // #2442 — [expr.prim.paren]/1: `(a.f)(args)` / `(p->f)(args)` is
    // `a.f(args)` / `p->f(args)` when the member names member FUNCTIONS
    // (static ones included): expose the member access to the one
    // member-call path, which ranks, pins, types and lowers it (virtual
    // dispatch stays). A DATA member — a callable object, a pointer or
    // reference to function — is not unwrapped: the parenthesised callee
    // stays an object call / indirect call. Asked here and not in the
    // resolver's mark_walk, which unwraps `(f)(args)`, because the
    // member set is the object's class's, known once its type is.
    if (node.kind == NodeKind::CallExpr && node.children.size() == 2
        && node.children[0] && node.children[1]
        && node.children[0]->kind == NodeKind::ParenExpr
        && node.children[1]->kind == NodeKind::ArgList) {
        NodePtr* slot = &node.children[0];
        while ((*slot)->kind == NodeKind::ParenExpr
               && (*slot)->children.size() == 1 && (*slot)->children[0]) {
            slot = &(*slot)->children[0];
        }
        bool functions_only = false;
        if ((*slot)->kind == NodeKind::MemberAccess) {
            resolve_member_call(st, registry, diagnostics, **slot, here,
                                *node.children[1], nullptr,
                                &functions_only);
        }
        if (functions_only) {
            NodePtr member = std::move(*slot);
            node.children[0] = std::move(member);
            ++resolve_overloads_change_count;
        }
    }
    if (NodePtr call = explicit_object_call(node, st, here)) {
        node.kind = NodeKind::CallExpr;
        node.punct_id = {};
        node.children = std::move(call->children);
        node.resolved_decl = nullptr;
        ++resolve_overloads_change_count;
    }
    if (node.kind == NodeKind::CallExpr && node.children.size() >= 2) {
        Node& callee = *node.children[0];
        const Node& args = *node.children[1];
        const Declaration* before = node.resolved_decl;
        std::string_view range_fn;
        const Scope* range_class = nullptr;
        const bool range_for_call = callee.kind == NodeKind::MemberAccess
            && range_for_member_call(node, range_fn);
        // `a.get()` and `f(a.v)` where the class of `a` is a guess: no later round would ask for the function again.
        const long guesses = undecided_alias_pick_count();
        std::vector<std::pair<Node*, const Declaration*>> pins;
        const bool named = callee.kind == NodeKind::MemberAccess || callee.kind == NodeKind::NameRef || callee.kind == NodeKind::TemplateId
            || callee.kind == NodeKind::QualifiedName;
        if (named && !before && g_pattern_depth == 0 && !registry.arguments_are_final()) collect_pins_of_callee(callee, pins);
        if (callee.kind == NodeKind::MemberAccess) {
            resolve_member_call(st, registry, diagnostics, callee, here, args,
                                range_for_call ? &range_class : nullptr);
        }
        if (range_for_call && !range_class) {
            range_class = range_class_from_type_pin(
                st, registry, *callee.children[0], here);
        }
        if (range_for_call && range_class
            && rewrite_range_for_to_adl(st, registry, node, range_class,
                                        here)) {
            // #1931 — `callee` / `args` no longer name the live children.
            Node& fn = *node.children[0];
            resolve_callee(st, registry, diagnostics, fn, here,
                           *node.children[1]);
            node.resolved_decl = fn.resolved_decl;
            ++resolve_overloads_change_count;
        } else if (callee.kind == NodeKind::MemberAccess) {
            // Mirror the resolution onto the CallExpr so `infer_type`
            // reads the picked function's return type uniformly via
            // `expr.resolved_decl`. Chained calls (`a.foo().bar()`)
            // depend on this when bar()'s receiver is foo()'s result.
            if (callee.children.size() == 2) {
                node.resolved_decl = callee.children[1]->resolved_decl;
            }
        } else if (callee.kind == NodeKind::CallExpr
                    || callee.kind == NodeKind::LambdaExpr
                    || callee.kind == NodeKind::ParenExpr
                    || callee.kind == NodeKind::NamedCast
                    || callee.kind == NodeKind::CastExpr
                    || callee.kind == NodeKind::SubscriptExpr) {
            resolve_object_expression_call(st, registry, diagnostics,
                                           node, callee, here, args);
            // #1940 — an object of class type called through its
            // `operator()`; the callee's own pin (the class of a
            // functional cast, the function of a call result) never
            // describes the outer call. This also holds when the result
            // is a function pointer (#2381): it has no operator() pin.
            // An overloaded subscript (`m["+"](40, 2)`) is the same
            // shape: its `operator[]` pin used to be copied onto the
            // call, whose arguments were then checked against it.
        } else {
            resolve_callee(st, registry, diagnostics, callee, here, args);
            if (callee.resolved_decl) {
                node.resolved_decl = callee.resolved_decl;
            }
        }
        if (!pins.empty() && node.resolved_decl && undecided_alias_pick_count() != guesses && node.children[0].get() == &callee) {
            std::vector<std::pair<Node*, const Declaration*>> now;
            collect_pins_of_callee(callee, now);
            // (A part that was replaced is another one.)
            if (std::equal(pins.begin(), pins.end(), now.begin(), now.end(), [](const auto& a, const auto& b) { return a.first == b.first; })) {
                for (const auto& [name, pin] : pins) name->resolved_decl = pin;
                node.resolved_decl = nullptr;
                registry.note_argument_without_verdict();
            }
        }
        if (!before && node.resolved_decl) ++resolve_overloads_change_count;
        if (!node.resolved_decl || node.resolved_decl->kind != DeclKind::Function) {
            if (const Declaration* f = conversion_for_object_call(*node.children[0], *node.children[1],
                                                                  st, here, &registry)) {
                NodePtr object = std::move(node.children[0]);
                node.children[0] = call_of_conversion_function(std::move(object), *f);
                node.resolved_decl = nullptr;
                ++resolve_overloads_change_count;
            }
        }
    } else if (waits_for_instantiation(node)) {
        // The instance's walk picks the function.
    } else if (node.kind == NodeKind::BinaryOp && node.children.size() == 2) {
        std::vector<const Node*> args = {
            node.children[0].get(), node.children[1].get()
        };
        const Declaration* before = node.resolved_decl;
        OperandTypeMemoScope operand_memo(node);  // time7
        if (!before
            && operand_provably_non_class(*node.children[0], st, here,
                                          &registry)
            && operand_provably_non_class(*node.children[1], st, here,
                                          &registry)) {
            // Built-in operator ([over.match.oper]/1): nothing to pick.
            ++g_builtin_binops;
        } else {
            resolve_operator(st, registry, diagnostics, node, here, args,
                              op_name_for_punct(node.punct_id));
        }
        if (!before && node.resolved_decl) ++resolve_overloads_change_count;
    } else if (node.kind == NodeKind::CommaExpr
                && node.children.size() >= 2) {
        resolve_comma_operators(st, registry, diagnostics, node, here);
    } else if (node.kind == NodeKind::UnaryOp && node.children.size() == 1) {
        std::vector<const Node*> args = {node.children[0].get()};
        const Declaration* before = node.resolved_decl;
        resolve_operator(st, registry, diagnostics, node, here, args,
                          op_name_for_punct(node.punct_id));
        if (!before && node.resolved_decl) ++resolve_overloads_change_count;
    } else if (node.kind == NodeKind::PostfixUnaryOp
                && node.children.size() == 1) {
        // C++ postfix `a++` / `a--` carry a dummy `int` parameter
        // that distinguishes them from the prefix form (which is
        // unary). Build a stack-local IntegerLit so the picker
        // matches against the 2-param signature.
        Node dummy;
        dummy.kind = NodeKind::IntegerLit;
        std::vector<const Node*> args = {node.children[0].get(), &dummy};
        const Declaration* before = node.resolved_decl;
        resolve_operator(st, registry, diagnostics, node, here, args,
                          op_name_for_punct(node.punct_id));
        if (!before && node.resolved_decl) ++resolve_overloads_change_count;
    } else if (node.kind == NodeKind::SubscriptExpr
                && node.children.size() >= 2) {   // `m[i, j]` too ([over.sub])
        std::vector<const Node*> args;
        for (const NodePtr& c : node.children) args.push_back(c.get());
        const Declaration* before = node.resolved_decl;
        resolve_operator(st, registry, diagnostics, node, here, args, "operator[]");
        if (!before && node.resolved_decl) ++resolve_overloads_change_count;
    } else if (node.kind == NodeKind::CoAwaitExpr) {
        // #3284 — the `await_resume` whose value the expression is: its
        // declared return type is the expression's value category
        // (value_category.h).
        if (!node.resolved_decl) {
            const Declaration* resume = nullptr;
            if (awaited_value_type(st, node, here, &resume) && resume) {
                node.resolved_decl = const_cast<Declaration*>(resume);
                ++resolve_overloads_change_count;
            }
        }
    } else if (node.kind == NodeKind::VarDecl) {
        reopen_range_for_auto_slot(node);
        // CB-170 — seed member-template ctor instances into the
        // registry during semantics so their bodies get scanned by the
        // following `instantiate_all` (materialising nested templates
        // like `new H<T>`).
        maybe_instantiate_template_ctor(st, registry, diagnostics, node, here);
    }
    ask_constructor_constraints(st, node, here);
    // w73 — [over.over] targets: an initialiser, an argument at a
    // function-pointer parameter of the selected callee, the right
    // operand of an assignment to a function pointer.
    select_by_target_sites(st, registry, diagnostics, node, here);
}

}  // namespace

// What the tree of a function is made of and what its names are pinned to.
void fingerprint(const Node& n, std::uint64_t& h) {
    const auto mix = [&h](std::uint64_t v) { h = (h ^ v) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; };
    mix(n.serial);
    mix(reinterpret_cast<std::uintptr_t>(n.resolved_decl));
    mix(static_cast<std::uint64_t>(n.kind) << 32 | n.children.size());
    for (const auto& c : n.children)
        if (c) fingerprint(*c, h);
}
std::uint64_t fingerprint(const Node& n) {
    std::uint64_t h = 0;
    fingerprint(n, h);
    return h;
}

namespace {

// Does the site `n`, resolved just now, wait for an instance or a type? The built-in
// operator, a call through a pointer and a functional cast have no declaration to pin.
bool site_is_open(const Node& n, SymbolTable& st, Scope* here, const InstanceRegistry& registry) {
    const auto typed = [&](const Node& e) { return infer_type(e, st, here, &registry) != nullptr; };
    switch (n.kind) {
    case NodeKind::CallExpr: case NodeKind::BinaryOp: case NodeKind::UnaryOp: case NodeKind::PostfixUnaryOp:
    case NodeKind::SubscriptExpr:
        if (n.resolved_decl) return n.resolved_decl->is_template;
        if (n.kind == NodeKind::CallExpr) return !typed(n);
        return !std::all_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
            return c && (operand_provably_non_class(*c, st, here, &registry) || typed(*c));
        });
    case NodeKind::VarDecl:
        return !n.children.empty() && n.children[0] && type_contains_auto_anchor(*n.children[0]);
    default: return false;
    }
}

void walk(SymbolTable& st, InstanceRegistry& registry, Diagnostics& diagnostics, Node& node, Scope* current) {
    const bool function = g_function_depth == 0
        && (node.kind == NodeKind::FuncDef || node.kind == NodeKind::CtorDef || node.kind == NodeKind::DtorDef
            || node.kind == NodeKind::OutOfLineDtorDef || node.kind == NodeKind::TemplateDecl);
    auto& settled = st.settled_functions();
    if (function && g_unsettled_only) {
        const auto it = settled.find(node.serial);
        if (it != settled.end() && it->second == fingerprint(node)) return;
    }
    if (g_instance_body_depth > 0
        && (function || node.kind == NodeKind::FuncDecl || node.kind == NodeKind::CtorDecl)
        && member_is_refused(node, st)) return;
    if (!function) {
        walk_node(st, registry, diagnostics, node, current);
        if (node.kind == NodeKind::VarDecl && g_pattern_depth == 0) AutoTypesKept::initializer_resolved(node);
        if (g_pattern_depth == 0) {
            Scope* const own = st.scope_for(&node);
            if (site_is_open(node, st, own ? own : current, registry)) ++g_open_sites;
        }
        return;
    }
    const std::size_t open_before = g_open_sites;
    {
        struct InFunction {
            InFunction() { ++g_function_depth; }
            ~InFunction() { --g_function_depth; }
        } in_function;
        const AutoTypesKept auto_types;
        walk_node(st, registry, diagnostics, node, current);
    }
    if (g_open_sites == open_before) settled[node.serial] = fingerprint(node);
    else settled.erase(node.serial);
}

// Forward decl to refer to the change counter defined inside the
// anonymous namespace above. The counter is `thread_local`; reading
// it before each pass and after walk gives a transition count.
extern thread_local int g_builtin_binops;

}  // namespace
}  // namespace overload_internal

// The per-entry half of the registry walk, shared by the two callers
// below (#855). Every materialised instance body is resolved in ITS
// OWN scope — `st.scope_for(tree)`, root only as a fallback — because
// a name inside an instance must see the instance's template params,
// not the TU root. One copy so the whole-registry pass and the
// tail-only pass can never drift apart.
static void resolve_one_instance_tree(SymbolTable& st,
                                      InstanceRegistry& registry,
                                      Diagnostics& diagnostics,
                                      Instance* entry) {
    if (!entry || entry->pruned || !entry->tree) return;
    Node* tree = entry->tree.get();
    Scope* tree_scope = st.scope_for(tree);
    // #1394 — an INSTANCE body is never judged for viability. C++
    // instantiates a class template's member only when it is USED
    // ([temp.inst]/3); cpplet instantiates every member eagerly
    // (#1398), so a member that the program never calls is present
    // here anyway, ranked against the instance's own T. Judging it
    // turns that known-silent gap into a rejection of a VALID program
    // (`template<class T> struct W { int unused(){ T c; return g(c); } };`
    // with only `used()` called). This is the ONE funnel every
    // instance-body walk goes through — both `resolve_overloads`'
    // whole-registry pass and `resolve_overloads_in_new_instances`'
    // tail-only pass — so the verdict is TU-ROOT-ONLY by construction,
    // and stays so through any re-entry (a pick during the root walk
    // that materialises an instance and resolves it on the spot).
    // RAII, not a bare pair (the round-3 review): an exception escaping
    // `walk` would otherwise leave recording disarmed for the rest of
    // the pass — silence, the failure mode this verdict exists to end.
    struct DisarmRecording {
        bool prev = g_record_unviable;
        DisarmRecording() { g_record_unviable = false; }
        ~DisarmRecording() { g_record_unviable = prev; }
    } disarm_recording;
    struct InstanceBody {
        InstanceBody() { ++g_instance_body_depth; }
        ~InstanceBody() { --g_instance_body_depth; }
    } instance_body;
    struct OutsideTemplates {
        int heads = std::exchange(g_pattern_depth, 0), functions = std::exchange(g_function_depth, 0);
        ~OutsideTemplates() { g_pattern_depth = heads; g_function_depth = functions; }
    } outside_templates;
    // #1701 — the discarded arm of an `if constexpr` whose condition
    // is decided already is removed BEFORE the walk can pick (and
    // instantiate) through it ([stmt.if]/2).
    semantics::evaluate_if_constexpr_of_new_instance(*entry, st);
    // #1701 — what this body requests is one level deeper than it.
    EnclosingInstanceDepth enclosing_depth(entry->depth);
    walk(st, registry, diagnostics, *tree,
          tree_scope ? tree_scope : &st.root());
}

bool resolve_overloads(SymbolTable& st,
                       InstanceRegistry& registry,
                       Diagnostics& diagnostics,
                       Node& root, ResolveScope what) {
    struct Unsettled {
        bool before = g_unsettled_only;
        explicit Unsettled(bool only) { g_unsettled_only = only; }
        ~Unsettled() { g_unsettled_only = before; }
    } unsettled(what == ResolveScope::Unsettled);
    // #3296 — this pass writes expressions into the root, by moving the
    // operands written there, by building nodes that declare nothing, or
    // by copying a default argument or regrouping a comma expression (both
    // `bump_named_node_epoch`: a lambda there has declarations in its body).
    semantics::FoldMapWindow fold_maps(st, "resolve_overloads");
    resolve_overloads_change_count = 0;
    const UntypedObjectCalls untyped_calls(resolve_overloads_change_count);
    g_builtin_binops = 0;
    // #638 — the dedup memo must not survive across passes:
    // instantiation between rounds changes the candidate buckets, and
    // nothing may dangle into a later compilation stage.
    g_drop_fwd_cache.clear();
    // #1394 — recording is armed for the TU-ROOT walk only: the
    // functions and class members WRITTEN in this translation unit,
    // outside every template body. `resolve_one_instance_tree` below
    // disarms it for the registry walk (see the note there — eager
    // instantiation, #1398). Each call restarts the record: what
    // `report_unviable_calls` drains is the LAST walk's answer, and
    // the caller only drains after a walk that changed nothing.
    g_unviable_calls.clear();
    g_record_unviable = true;
    g_template_body_depth = 0;
    g_verdict_mute_depth = 0;
    g_requirement_depth = 0;
    struct RecordingGuard {
        ~RecordingGuard() { g_record_unviable = false; }
    } recording_guard;
    const std::size_t pre_instances = registry.entries().size();
    walk(st, registry, diagnostics, root, &st.root());
    // Also walk every materialised instance's body so calls *inside*
    // template bodies (e.g. `describe(x)` inside an instantiated
    // `run<T>`) get their callee resolved. The picker may itself
    // create new instances during this walk; we iterate by index so
    // newly-appended entries get visited too. Re-read `entries()` each
    // step and hold only the raw `Instance*` — an append can reallocate
    // the vector out from under a reference into it.
    semantics::DiscardedStatements discarded(st);
    for (std::size_t i = 0; i < registry.entries().size(); ++i) {
        resolve_one_instance_tree(st, registry, diagnostics,
                                   registry.entries()[i].get());
    }
    const std::size_t created = registry.entries().size() - pre_instances;
    if (std::getenv("CPPLET_DBG_CHAIN")) {
        std::fprintf(stderr, "[DBG-CHAIN] resolve_overloads pins=%d"
                             " inst_created=%d builtin=%d\n",
                     resolve_overloads_change_count, (int)created,
                     g_builtin_binops);
    }
    // Progress is "this pass changed something the next pass can build
    // on" — a newly pinned callsite OR a newly materialised instance.
    // The instance half is NOT redundant: several picker paths create
    // an instance without pinning anything — `maybe_instantiate_
    // template_ctor` bypasses `pick_best` and never sets
    // `resolved_decl`, and a re-pin from a primary decl to its instance
    // is not the null→non-null transition the counter above records.
    // Without it, a round whose only outcome was instantiation reads as
    // "no progress" and the caller's fixpoints stop one hop early: the
    // AST is handed on with callsites the *next* hop would have
    // resolved still unpinned, and the IR lowerer silently falls back
    // to the first same-arity overload — a wrong-answer bug, not a
    // missing-symbol one. See #330 and
    // tests/unit/tree_interp/chain_instance_only_progress.in.
    return resolve_overloads_change_count > 0 || created > 0;
}

// #1394 — drain the LAST full walk's viability verdicts into the
// diagnostics sink. The caller (compiler.cpp `run_pipeline`) must call
// this only after the resolve fixpoint has CONVERGED — the round after
// which no instance was created, no callsite was pinned and no `auto`
// was deduced. Before that point a refusal can still mean "not yet".
// Records are deduplicated by (line, column, message) because one
// source call site inside a class-template body exists once per
// materialised instance tree.
void report_unviable_calls(Diagnostics& diagnostics) {
    std::unordered_set<std::string> seen;
    for (const UnviableCall& u : g_unviable_calls) {
        std::string key = std::to_string(u.loc.line) + ":"
                          + std::to_string(u.loc.column) + ":" + u.message;
        if (!seen.insert(std::move(key)).second) continue;
        diagnostics.error(u.loc, u.message);
    }
    g_unviable_calls.clear();
}

// #855 — `resolve_overloads` restricted to the registry tail. Same
// walk, same per-entry scope selection; it just skips the TU root and
// every entry the caller already had. Header carries the rationale.
bool resolve_overloads_in_new_instances(SymbolTable& st,
                                        InstanceRegistry& registry,
                                        Diagnostics& diagnostics,
                                        std::size_t first_entry,
                                        const std::vector<LateObject>& objects) {
    resolve_overloads_change_count = 0;
    g_builtin_binops = 0;
    // Same reason as `resolve_overloads` (#638): the dedup memo must
    // not survive across passes — instantiation between rounds changes
    // the candidate buckets.
    g_drop_fwd_cache.clear();
    const std::size_t pre_instances = registry.entries().size();
    // Same index loop as `resolve_overloads`' registry pass, same
    // per-entry helper — only the starting index differs. Growing on
    // purpose: the walk may append further instances and those need
    // visiting too (the nested-walker chain
    // `tget<U, Head, Tail...>` → `tget<U, Tail...>` is exactly this).
    semantics::DiscardedStatements discarded(st);
    for (const LateObject& o : objects) walk(st, registry, diagnostics, *o.declaration, o.scope);
    for (std::size_t i = first_entry; i < registry.entries().size(); ++i) {
        resolve_one_instance_tree(st, registry, diagnostics,
                                   registry.entries()[i].get());
    }
    const std::size_t created = registry.entries().size() - pre_instances;
    if (std::getenv("CPPLET_DBG_CHAIN")) {
        std::fprintf(stderr, "[DBG-CHAIN] resolve_overloads_in_new_instances"
                             " from=%d pins=%d inst_created=%d"
                             " builtin=%d\n",
                     (int)first_entry, resolve_overloads_change_count,
                     (int)created, g_builtin_binops);
    }
    return resolve_overloads_change_count > 0 || created > 0;
}
