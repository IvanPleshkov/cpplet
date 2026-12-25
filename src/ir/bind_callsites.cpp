#include "ir/lower_internal.h"
#include "ir/callable_select.h"
#include "semantics/canonical_name.h"
#include "semantics/value_category.h"

#include <cstdio>
#include <cstdlib>
#include <unordered_set>

// Two-pass refactor — binding pass.
//
// This file groups the per-call-site resolution helpers and the
// walker that pre-populates the side-table. Each
// `resolve_*_target` function takes an AST node and returns the
// `Function*` to dispatch to (or nullptr when the site resolves
// to a primitive op / aggregate-init / function-pointer call /
// any other shape that's not a user-defined member).
//
// `bind_callsites_in_body` is called from `Lowerer::lower_bodies`
// at the start of each per-function iteration. The `lower_*`
// IR-emission paths consult `callsite_target_` first; on a miss
// they fall back to live `resolve_*_target` so binding-pass gaps
// (e.g. the speculative-LHS-lower path that needs runtime
// `var_map_`) don't regress correctness.

namespace ir {

// #1238 — the by-NAME callee rescue's trace switch, read once. The
// rescue is the last thing between an UNPINNED callee and a silent
// wrong target, so every firing is printed under `CPPLET_DBG_CHAIN=1`;
// off by default because the golden protocol asserts on combined
// stdout+stderr.
static const bool kDbgCalleeRescue =
    std::getenv("CPPLET_DBG_CHAIN") != nullptr;

namespace detail {

// #1241 census — the by-NAME callee rescue's own accounting.
// `firings` counts every unqualified fallback pick; `multi_viable`
// counts the picks that had MORE THAN ONE viable candidate, i.e. the
// picks decided by arity + SOURCE ORDER alone — which is also, exactly,
// the set a `viable > 1 => DECLINE` arm would refuse, so there is no
// separate "declined" number to keep (round 1 printed one and never
// incremented it). Printed once at teardown under `CPPLET_DBG_CHAIN=1`,
// the way `[key-stat]` is.
//
// #1309 — a `multi_viable` pick over a set of METHODS is no longer
// decided by source order: it goes through the same
// `repick_method_by_score` the explicit-receiver path uses, so the
// number now counts "the resolver left this set to the IR" rather than
// "this set was settled by declaration position". It is also exact now
// without the trace — the candidate walk no longer stops at the first
// hit, because the re-pick needs the whole set.
namespace {
struct RescueCensus {
    long firings = 0;
    long multi_viable = 0;
    ~RescueCensus() {
        if (!std::getenv("CPPLET_DBG_CHAIN")) return;
        if (!firings && !multi_viable) return;
        std::fprintf(stderr,
                     "[rescue-stat] rescue firings=%ld viable>1=%ld\n",
                     firings, multi_viable);
    }
};
RescueCensus g_rescue_census;
}  // namespace

// Two-pass refactor (slice 1 — overloadable BinaryOp).
// Walks a function body AST in lexical order; for every
// `BinaryOp` node, runs `resolve_binary_op_target` and
// memoises the result in `callsite_target_`. Called from
// `lower_bodies` at the start of each per-function iteration,
// AFTER the same state setup that `lower_stmt` will see
// (`current_fn_` / `var_map_` / `current_scope_` / `this_var_`
// / `block_locals_` cleared) — so the speculative `lower_expr`
// calls inside `resolve_binary_op_target` see the same state
// they would at lowering time.
//
// Doesn't descend into nested function bodies (FuncDef /
// CtorDef / DtorDef / LambdaExpr) — those get their own
// `pending_bodies_` entries and bind themselves.
void Lowerer::bind_callsites_in_body(const Node& root) {
    // #1089 — the walk runs before the body is lowered: a resolution that
    // had to guess because a local's type is not known yet must not be
    // memoised, or the guess outlives the moment the answer becomes
    // knowable. See the tie-break in `resolve_binary_op_target`.
    struct BindingPass {
        Lowerer& lo; bool prev;
        explicit BindingPass(Lowerer& l) : lo(l), prev(l.binding_pass_) { lo.binding_pass_ = true; }
        ~BindingPass() { lo.binding_pass_ = prev; }
    } __bp(*this);
    struct Walker {
        Lowerer& self;
        // Names are looked up where they stand, as `lower_stmt` does: a local
        // of an inner block hides a parameter, a member or a global.
        void visit(const Node& n) {
            Scope* const outer = self.current_scope_;
            if (n.kind != NodeKind::FuncDef && n.kind != NodeKind::CtorDef && n.kind != NodeKind::DtorDef
                && n.kind != NodeKind::LambdaExpr && n.kind != NodeKind::ClassDecl) {
                if (Scope* s = self.st_.scope_for(&n)) self.current_scope_ = s;
            }
            visit_in_scope(n);
            self.current_scope_ = outer;
        }
        void visit_in_scope(const Node& n) {
            if (n.kind == NodeKind::BinaryOp) {
                if (Function* tgt = self.resolve_binary_op_target(n)) {
                    self.callsite_target_[NodeKey{&n}] = tgt;
                }
            }
            if (n.kind == NodeKind::CallExpr
                && !n.children.empty()
                && n.children[0]) {
                const Node& callee = *n.children[0];
                if (callee.kind == NodeKind::NameRef
                    || callee.kind == NodeKind::TemplateId
                    || callee.kind == NodeKind::QualifiedName) {
                    if (Function* tgt = self.resolve_call_target_free(n, callee)) {
                        self.callsite_target_[NodeKey{&n}] = tgt;
                    }
                } else if (callee.kind == NodeKind::MemberAccess
                           && callee.children.size() >= 2
                           && callee.children[1]
                           && callee.children[1]->kind == NodeKind::NameRef) {
                    if (Function* tgt = self.resolve_member_call_target_pinned(
                            *callee.children[1])) {
                        self.callsite_target_[NodeKey{&n}] = tgt;
                    }
                }
            }
            if (n.kind == NodeKind::UnaryOp
                || n.kind == NodeKind::PostfixUnaryOp) {
                if (Function* tgt = self.resolve_unary_op_target(n)) {
                    self.callsite_target_[NodeKey{&n}] = tgt;
                }
            }
            if (n.kind == NodeKind::SubscriptExpr) {
                if (Function* tgt = self.resolve_subscript_target(n)) {
                    self.callsite_target_[NodeKey{&n}] = tgt;
                }
            }
            // Don't recurse into nested function bodies — they
            // have their own bind/lower pair via
            // `pending_bodies_`.
            if (n.kind == NodeKind::FuncDef
                || n.kind == NodeKind::CtorDef
                || n.kind == NodeKind::DtorDef
                || n.kind == NodeKind::LambdaExpr) {
                return;
            }
            for (const auto& c : n.children) {
                if (c) visit(*c);
            }
        }
    };
    Walker{*this}.visit(root);
}

namespace {

// Ref-kind of a method's first user-visible parameter, read off the IR
// TYPE. `T&` and `T&&` are distinct types now (`Type::ref_is_rvalue`),
// so this no longer has to be answered on the AST side — the AST walk
// below survives only for a parameter whose type failed to lower.
// (`const` is still absent from the IR type model; nothing here needs
// it, and it is a separate question from the reference form.)
// Returns 2 for `T&&`, 1 for `T&`, 0 for a by-value param and -1 when
// the method has neither a usable type nor `ast_back`.
int first_param_ref_kind(const Function* m) {
    if (!m) return -1;
    // The IR type answers this directly — including for SYNTHESIZED
    // special members, which have no ParamDecl AST at all and used to
    // need the `is_rvalue_ref_param` flag (#466/#470) to say whether
    // they were the copy or the move form.
    if (m->params.size() >= 2 && m->params[1] && m->params[1]->type) {
        const TypePtr pt = m->params[1]->type;
        if (pt->kind == TypeKind::Reference) {
            return pt->ref_is_rvalue ? 2 : 1;
        }
        return 0;   // by-value parameter
    }
    // Only a parameter whose type failed to lower falls through to
    // reading the AST.
    if (!m->ast_back) return -1;
    const Node& fn_ast = *m->ast_back;
    if (fn_ast.children.size() < 3 || !fn_ast.children[2]) return -1;
    const Node& pl = *fn_ast.children[2];
    if (pl.kind != NodeKind::ParamList) return -1;
    const Node* first_pd = nullptr;
    for (const auto& c : pl.children) {
        if (c && c->kind == NodeKind::ParamDecl) {
            first_pd = c.get();
            break;
        }
    }
    if (!first_pd || first_pd->children.empty()) return -1;
    const Node* pt = first_pd->children[0].get();
    // Peel QualifiedType (const).
    while (pt && pt->kind == NodeKind::QualifiedType
           && !pt->children.empty()) {
        pt = pt->children[0].get();
    }
    if (!pt) return -1;
    if (pt->kind != NodeKind::ReferenceType) return 0;
    return pt->punct_id == PunctuatorId::LogicalAnd ? 2 : 1;
}

// Name-agnostic declarator shape of a parameter type: the spine of
// pointer / reference / array / cv wrappers around the terminal
// type, with the terminal's spelling dropped. A primary template's
// `const CharT*` and its instantiated clone's `const char*` both
// spell "pc."; a plain `CharT` spells ".". Used to tell same-arity
// member overloads apart without depending on how far substitution
// rewrote the type name.
std::string declarator_shape(const Node* t) {
    std::string s;
    while (t) {
        switch (t->kind) {
            case NodeKind::PointerType: s += 'p'; break;
            case NodeKind::MemberPointerType: s += 'm'; break;
            case NodeKind::ReferenceType:
                s += (t->punct_id == PunctuatorId::LogicalAnd) ? 'R' : 'r';
                break;
            case NodeKind::ArrayType: s += 'a'; break;
            case NodeKind::QualifiedType:
                s += (t->keyword_id == KeywordId::Const) ? 'c' : 'q';
                break;
            default: s += '.'; return s;
        }
        if (t->children.empty() || !t->children[0]) break;
        t = t->children[0].get();
    }
    return s;
}

// #1515 — the method of `cls` (or of one of its bases, nearest first)
// whose body is the instantiator's CLONE of `pinned`, the declaration
// the resolver chose: the clone keeps the declaration's source
// position. The resolver pins a class-template member by its PRIMARY
// declaration; the name + arity + declarator-shape fallbacks that map
// it onto the instance cannot tell overloads apart by a non-reference
// BASE type (`operator<<(bool)` / `(int)` / `(double)` all read `.`),
// so every `os << 7` on a class-template instance bound the first
// declared overload. A member inherited from a base INSTANCE
// (`basic_ostringstream<char>` → `basic_ostream<char>`) is found
// through the base walk. Null when no clone matches (a pin that is not
// a template member, or an out-of-line definition whose clone sits
// elsewhere) — the callers keep their fallbacks.
static Function* method_cloned_from(Class* cls, std::string_view name,
                                    const Node& pinned) {
    const SourceLocation& pin_loc = pinned.start_loc;
    std::vector<Class*> level{cls};
    std::unordered_set<Class*> seen{cls};
    while (!level.empty()) {
        std::vector<Class*> next;
        for (Class* c : level) {
            for (Function* m : c->methods) {
                if (m->name != name || m->owning_class != c) continue;
                if (!m->ast_back) continue;
                const SourceLocation& ml = m->ast_back->start_loc;
                if (ml.offset == pin_loc.offset && ml.line == pin_loc.line
                    && ml.column == pin_loc.column) {
                    return m;
                }
            }
            for (Class* b : c->bases) {
                if (b && seen.insert(b).second) next.push_back(b);
            }
            for (Class* b : c->virtual_subobjects) {
                if (b && seen.insert(b).second) next.push_back(b);
            }
        }
        level = std::move(next);
    }
    return nullptr;
}

// Value category of an assignment's RHS, as far as the AST can tell:
// 2 = rvalue (prvalue or xvalue), 1 = lvalue, 0 = can't tell. The
// callers use this to break ties between a `const T&` and a `T&&`
// overload, and treat 0 as "keep the historical lvalue preference",
// so anything not confidently classified stays unknown.
// `inferred_type` is `infer_type` of the same expression (may be
// null).
//
// #1052 D8 — the LVALUE half of this judgement is NOT re-derived here:
// it is `value_category::is_lvalue_expr_shape`, the shared syntactic
// [basic.lval] classifier (value_category.h) that deduction, overload
// ranking, the ctor picker and the method re-pick scorer all read. What
// stays local is the split the shared boolean cannot express — "rvalue"
// (2) versus "can't tell" (0) — and the `CallExpr` arm, which reads
// `infer_type` because the callee pin may not exist yet. The three
// DIVERGENCE rows D8 kept (prefix `++`/`--`, the cast target walk,
// `ThisExpr` / C-style `CastExpr`) were retired by #1052 once #1227
// had stamped every ReferenceType: the first was byte-identical, the
// other two moved only to the clang answer after the SHARED predicate
// learned the cv-on-reference peel and `this`-is-a-prvalue. The truth
// table is in docs/design/consolidation/dups.md, row D8.
int rhs_value_category(const Node& e, const Node* inferred_type) {
    const Node* x = &e;
    while (x && x->kind == NodeKind::ParenExpr && !x->children.empty()) {
        x = x->children[0].get();
    }
    if (!x) return 0;
    // #1380 round 2 — [expr.comma]/1: the type and value category of a
    // comma expression are those of its RIGHT operand, so the answer is
    // the right operand's answer (`p = (0, mk(2));` on a move-only class
    // is a prvalue — the round-1 review's probe g, which the re-armed
    // deleted-operator report REFUSED as a copy).
    // #782 — a DISPATCHED `operator,` is a call, not the built-in comma:
    // it falls to the switch below with every other overloaded operator.
    if (x->kind == NodeKind::CommaExpr && !x->children.empty()
        && x->children.back()
        && !value_category::is_overloaded_comma(*x)) {
        return rhs_value_category(*x->children.back(), inferred_type);
    }
    switch (x->kind) {
        // An id-expression / member / subscript names an object: an
        // lvalue, even when the named entity's declared type is `T&&`.
        // A conditional is an lvalue only when BOTH result arms are
        // ([expr.cond]/4) — without that arm (#1000) the category
        // stayed 0, the `const T&` / `T&&` tie-break was skipped, no
        // target was picked and the assignment degraded to a memberwise
        // `Assign`: a bitwise copy of a temporary that is destroyed at
        // the end of the full expression. Both judgements belong to the
        // shared predicate, so the two halves cannot drift.
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
        case NodeKind::MemberAccess:
        case NodeKind::SubscriptExpr:
        case NodeKind::TernaryExpr:
        // `this` is a prvalue ([expr.prim.this]/2) — the shared
        // predicate's answer since #1052, which retired this site's
        // "can't tell" for it (`h = this;` against `operator=(P const&)`
        // / `operator=(P&&)` bound the lvalue overload; clang: `P&&`).
        case NodeKind::ThisExpr:
            return value_category::is_lvalue_expr_shape(*x) ? 1 : 2;
        case NodeKind::UnaryOp:
            // `*p` and a built-in prefix `++`/`--` are lvalues (the
            // shared predicate's answer, #1405 included: an OVERLOADED
            // prefix operator answers from its return type); the other
            // unary shapes are left unknown rather than guessed.
            //
            // #1052 — the prefix `++`/`--` DIVERGENCE (this arm used to
            // answer 0 there) is retired: every consumer reads 0 and 1
            // alike for a non-call operand (`rhs_vc == 2 ? 2 : 1`; the
            // #1380 recovery only rewrites a 0 for a CallExpr), so the
            // switch was byte-identical on tree_interp / tree_ir /
            // resolved_ast and std string / vector / memory / utility.
            return value_category::is_lvalue_expr_shape(*x) ? 1 : 0;
        case NodeKind::NamedCast:
        case NodeKind::CastExpr:
            // `static_cast<T&&>(x)` is the canonical `std::move`
            // spelling — an xvalue. A cast to a non-reference type
            // yields a prvalue; a cast to `T&` an lvalue. A C-style
            // cast follows the same rule ([expr.cast]/1).
            //
            // #1052 — the local target-type walk (and its DIVERGENCE
            // note) is retired: the shared predicate now peels the
            // cv-qualifier a substituted `static_cast<const T>` puts on
            // a reference target, which was the one shape that walk
            // saw and it did not, and an UNSTAMPED ReferenceType no
            // longer reaches here (#1227 stamped every builder).
            if (x->children.empty() || !x->children[0]) return 0;
            return value_category::is_lvalue_expr_shape(*x) ? 1 : 2;
        case NodeKind::IntegerLit:
        case NodeKind::FloatLit:
        case NodeKind::CharLit:
        case NodeKind::BoolLit:
        case NodeKind::NullPtrLit:
        case NodeKind::NewExpr:
        // `m = {U(5), 5}`: the parameter binds a temporary made from the list.
        case NodeKind::InitList:
            // The shared predicate agrees these are not lvalues; the
            // confident "rvalue" (2) rather than "unknown" (0) is this
            // classifier's own knowledge.
            return 2;
        case NodeKind::CallExpr:
            // A call is a prvalue unless it returns a reference. The
            // shared predicate answers the same question off the
            // callee's RESOLVED DECL; this site is handed `infer_type`
            // of the expression instead, which is available at binding
            // time when the decl pin is not, so it keeps its own read.
            //
            // #1523 — the inferred type is the return type AS DECLARED,
            // so `reference front()` answers the alias name `reference`
            // (`using reference = value_type&;`), not a ReferenceType;
            // reading every non-ReferenceType as a prvalue made
            // `a = v.front()` / `back()` / `at(0)` pick the MOVE
            // assignment and empty the live element. The shared reader
            // follows aliases (and a cv wrapper) before it judges.
            if (!inferred_type) return 0;
            switch (value_category::return_type_category(inferred_type)) {
                case value_category::OpCallCategory::LValue:  return 1;
                case value_category::OpCallCategory::XValue:  return 2;
                case value_category::OpCallCategory::PRValue: return 2;
                case value_category::OpCallCategory::Builtin: break;
            }
            if (inferred_type->kind != NodeKind::ReferenceType) return 2;
            return inferred_type->punct_id == PunctuatorId::LogicalAnd
                       ? 2 : 1;
        default:
            // Every other shape is "can't tell". (#1052 retired the last
            // DIVERGENCE row here: `ThisExpr` and the C-style `CastExpr`
            // now take the shared predicate above, and `CommaExpr` is
            // its right operand's answer at the top of this function.)
            return 0;
    }
}

// #1380 — the value category `rhs_value_category` could not name,
// recovered from the operand's SPECULATIVELY LOWERED IR node.
//
// `rhs_value_category`'s `CallExpr` arm answers "can't tell" (0)
// whenever `infer_type` had no answer for the call — cpplet's own
// `ph = require_typed(...)` (src/ir/lower_class_init.cpp) and
// `raw->body = build_body(...)` (src/ir/lower_collect.cpp) are two
// such sites, and the callers then fall back to the historical
// LVALUE preference, which hands the `const T&` / `T&&` tie-break to
// `unique_ptr`'s `= delete`d COPY assignment. But the recovery paths
// below already lower the operand to find its TYPE, and a call's
// category is a function of exactly that type ([expr.call]/1: a call
// is a prvalue unless the return type is a reference — an lvalue for
// `T&`, an xvalue for `T&&`), so the answer is right there and only
// needed reading.
//
// Deliberately narrow: only the shapes whose category the RETURN TYPE
// decides are recovered. Every other "can't tell" shape (`++x`, a
// `ThisExpr`, a comma expression) keeps its 0, because for those the
// IR type says nothing about the category — a `VarRef`'s type is the
// object's type, not a reference, and reading it as a prvalue would
// silently turn a copy into a move.
int recovered_value_category(const Node& e, const IrNode* ir) {
    const Node* x = &e;
    // A comma's category is its right operand's ([expr.comma]/1) and
    // the recovered IR node's type is that operand's, so peel it like
    // a paren (#1380 round 2).
    while (x && !x->children.empty()
           && ((x->kind == NodeKind::ParenExpr && x->children[0])
               || (x->kind == NodeKind::CommaExpr && x->children.back()
                   && !value_category::is_overloaded_comma(*x)))) {
        x = x->kind == NodeKind::ParenExpr ? x->children[0].get()
                                            : x->children.back().get();
    }
    if (!x || x->kind != NodeKind::CallExpr) return 0;
    if (!ir || !ir->type) return 0;
    if (ir->type->kind == TypeKind::Reference) {
        return ir->type->ref_is_rvalue ? 2 : 1;
    }
    return 2;
}

}  // namespace

// Contract in lower_internal.h.
const Node& Lowerer::object_in_list(const Node& e, const Class* cls) {
    if (!cls || e.kind != NodeKind::InitList || e.children.size() != 1 || !e.children[0]
        || e.children[0]->kind == NodeKind::InitList || e.children[0]->kind == NodeKind::DesignatedInit) return e;
    const NodePtr written = infer_type(*e.children[0], st_, current_scope_);
    const Node* type = written.get();
    while (type && (type->kind == NodeKind::ReferenceType || type->kind == NodeKind::QualifiedType)
           && !type->children.empty()) type = type->children[0].get();
    const TypePtr t = type ? lower_type(*type) : TypePtr{};
    return t && t->kind == TypeKind::Struct && t->class_def
        && (t->class_def == cls || callable_select::class_is_base_of(cls, t->class_def)) ? *e.children[0] : e;
}

// refbind S6 — contract in lower_internal.h.
int Lowerer::semantic_assign_pick(const std::vector<Function*>& cands,
                                  const Node& rhs, TypePtr rhs_t,
                                  Function** out) {
    using callable_select::BindingAnswer;
    *out = nullptr;
    if (!rhs_t || cands.empty()) return 0;
    const std::vector<TypePtr> types{rhs_t};
    const Node& operand = rhs_t->kind == TypeKind::Struct ? object_in_list(rhs, rhs_t->class_def) : rhs;
    const SemanticBindingVeto veto =
        binding_veto({&operand}, {nullptr}, InitCategory::AsWritten, &types);
    std::vector<Function*> live;
    for (Function* m : cands) {
        if (!m || m->params.size() < 2) return 0;
        const BindingAnswer a = veto.answer(*m, 0, 1);
        if (a == BindingAnswer::Unknown) return 0;
        if (a == BindingAnswer::Binds) live.push_back(m);
    }
    if (live.empty()) return 2;
    if (live.size() == 1) {
        *out = live.front();
        return 1;
    }
    if (live.size() == 2) {
        const int k0 = first_param_ref_kind(live[0]);
        const int k1 = first_param_ref_kind(live[1]);
        if (k0 == 2 && k1 == 1) { *out = live[0]; return 1; }
        if (k1 == 2 && k0 == 1) { *out = live[1]; return 1; }
    }
    return 3;
}

// Compute the overload-resolved class operator target (member
// `operator=`, `operator==`, etc) for a BinaryOp node. Returns
// nullptr when the operator doesn't resolve to a user-defined
// member — the caller falls back to primitive emission /
// assign-special-case logic.
//
// Extracted from `lower_binary_op` so the same resolution can
// run in the future binding pass (one place to maintain the
// recovery chain instead of one-per-op-site).
Function* Lowerer::resolve_binary_op_target(const Node& n) {
    if (n.children.size() < 2) return nullptr;
    // #404 — a synthesised REVERSED `==` candidate takes its receiver
    // from the RIGHT operand, while every receiver-probing fallback
    // below reads `n.children[0]`. Bind such a site through the direct
    // AST→IR map only: on a miss we return null and the site degrades
    // to the built-in comparison, exactly as it behaved before reversed
    // candidates existed — rather than probing the wrong operand.
    if (n.is_reversed_operands) {
        if (!n.resolved_decl || !n.resolved_decl->ast_node) return nullptr;
        auto rev = fn_ast_to_ir_.find(NodeKey{n.resolved_decl->ast_node});
        if (rev != fn_ast_to_ir_.end()) return rev->second;
        // #3038 — a member of a class TEMPLATE: the resolver pins the
        // PRIMARY's declaration, which has no Function; the call runs
        // the receiver's instance clone of it (#1515), and the receiver
        // of a reversed candidate is the RIGHT operand. The clone is
        // matched exactly (`method_cloned_from`), never by the name /
        // arity fallbacks the in-order path keeps.
        if (n.resolved_decl->owning_scope
            && n.resolved_decl->owning_scope->kind == ScopeKind::Class) {
            NodePtr recv_t = infer_type(*n.children[1], st_, current_scope_);
            const Node* probe = recv_t.get();
            while (probe && (probe->kind == NodeKind::ReferenceType
                             || probe->kind == NodeKind::QualifiedType)) {
                probe = probe->children.empty() ? nullptr
                                                : probe->children[0].get();
            }
            TypePtr recv_irt = probe ? lower_type(*probe) : TypePtr{};
            if (recv_irt && recv_irt->kind == TypeKind::Struct
                && recv_irt->class_def) {
                return method_cloned_from(recv_irt->class_def,
                                          n.resolved_decl->name,
                                          *n.resolved_decl->ast_node);
            }
        }
        return nullptr;
    }
    Function* target = nullptr;
    // Unresolved-decl fallback (CB-73): when `resolve_operator`
    // didn't pin `n.resolved_decl` — typical when LHS is a
    // class-template instance whose primary's member operator
    // has a template-dependent parameter type
    // (`typename C::value_type`), and `pick_best` couldn't rank
    // the dependent param against a concrete RHS — try a
    // direct member-operator lookup on the LHS's instance IR
    // Class via `find_method`. Restricted to overloadable
    // binary operators where the receiver naturally provides
    // `this` (compound-assign, comparison, plain `=`, plain
    // arithmetic on class lhs). The arity-1 form (LHS as
    // `this`, RHS as explicit arg) keeps find_method's
    // overload disambiguation aligned with the member's
    // signature.
    if (!n.resolved_decl) {
        std::string_view op_name;
        switch (n.punct_id) {
            case PunctuatorId::Assign:        op_name = "operator="; break;
            case PunctuatorId::PlusAssign:    op_name = "operator+="; break;
            case PunctuatorId::MinusAssign:   op_name = "operator-="; break;
            case PunctuatorId::StarAssign:    op_name = "operator*="; break;
            case PunctuatorId::SlashAssign:   op_name = "operator/="; break;
            case PunctuatorId::PercentAssign: op_name = "operator%="; break;
            case PunctuatorId::AmpAssign:     op_name = "operator&="; break;
            case PunctuatorId::PipeAssign:    op_name = "operator|="; break;
            case PunctuatorId::CaretAssign:   op_name = "operator^="; break;
            case PunctuatorId::LeftShiftAssign:
                                              op_name = "operator<<="; break;
            case PunctuatorId::RightShiftAssign:
                                              op_name = "operator>>="; break;
            default: break;
        }
        if (!op_name.empty()) {
            Class* recv_cls = nullptr;
            NodePtr recv_t = infer_type(*n.children[0], st_,
                                          current_scope_);
            // Detect the CB-76 shape: the LHS is a class-typed
            // method call / operator chain whose AST `resolved_decl`
            // points at the primary template. infer_type returns
            // the primary's return-type spelling (the injected
            // class name as a bare NameRef), which lower_type
            // can't resolve because that primary class has no
            // concrete IR Class. Recognise it as
            // `Reference(NameRef-or-QualifiedName)` with no
            // resolved_decl chain into the instance, and fall back
            // to lowering the LHS as IR (which honors its own
            // chain — `operator*` returns a Reference whose
            // pointee is the receiver's concrete IR class). The
            // narrow gate avoids double-lowering for plain LHSes
            // (primitive `int = int`, simple member access) that
            // would also emit the LHS's diagnostics twice.
            bool template_chain_shape = false;
            if (recv_t) {
                const Node* probe = recv_t.get();
                while (probe
                       && (probe->kind == NodeKind::ReferenceType
                            || probe->kind == NodeKind::QualifiedType)) {
                    if (probe->children.empty()
                        || !probe->children[0]) {
                        probe = nullptr;
                        break;
                    }
                    probe = probe->children[0].get();
                }
                if (probe) {
                    TypePtr recv_irt = lower_type(*probe);
                    recv_cls = (recv_irt
                        && recv_irt->kind == TypeKind::Struct)
                            ? recv_irt->class_def : nullptr;
                    if (!recv_cls
                        && recv_t->kind == NodeKind::ReferenceType
                        && (probe->kind == NodeKind::NameRef
                             || probe->kind == NodeKind::QualifiedName
                             || probe->kind == NodeKind::TemplateId)) {
                        template_chain_shape = true;
                    }
                }
            }
            if (!recv_cls && template_chain_shape) {
                IrNodePtr lhs_ir = lower_expr(*n.children[0]);
                if (lhs_ir && lhs_ir->type) {
                    TypePtr lhs_t = lhs_ir->type;
                    // Peel References only. A POINTER-typed LHS is a
                    // pointer VALUE (e.g. `*link` where `link` is
                    // `Node**`) — assigning through it is a pointer
                    // assign, not a dispatch to the pointee class's
                    // `operator=`; a real `*p = x` LHS lowers as
                    // Deref with the pointee type directly. #470
                    // made the old Pointer-peel live: it routed
                    // `*link = dead->bnext` into the synthesized
                    // `__umap_node::operator=`.
                    while (lhs_t && lhs_t->kind == TypeKind::Reference) {
                        lhs_t = lhs_t->pointee;
                    }
                    if (lhs_t
                        && lhs_t->kind == TypeKind::Struct
                        && lhs_t->class_def) {
                        recv_cls = lhs_t->class_def;
                    }
                }
            }
            // CB-76 follow-on: infer_type can return null for an
            // LHS that's a member-operator chain whose own
            // resolved_decl hasn't been pinned (`*it` where the
            // UnaryOp's operator* dispatch happens at lower time
            // via the `find_method` fallback). Restricted to
            // UnaryOp / CallExpr shapes — these are
            // operator-resolution chains whose return type IS a
            // class reference; primitive field access via
            // MemberAccess (`d.x` on a diamond-ambiguous member)
            // would also pass `recv_t == null` but lowering the
            // LHS twice prints the field-access diagnostic
            // twice. Lower the LHS speculatively and peel its
            // IR type's Reference to recover the class. Pointers
            // are NOT peeled — a Pointer-typed LHS is a pointer
            // VALUE (`*link` on a `Node**`), and assigning through
            // it must stay a primitive pointer assign rather than
            // dispatch to the pointee class's `operator=` (#470
            // made that latent misroute live; a genuine `*p = x`
            // LHS lowers as Deref with the pointee type already).
            if (!recv_cls) {
                const Node& lhs_ast = *n.children[0];
                const bool chain_shape =
                    lhs_ast.kind == NodeKind::UnaryOp
                    || lhs_ast.kind == NodeKind::CallExpr;
                if (chain_shape) {
                    IrNodePtr probe_lhs = lower_expr(lhs_ast);
                    if (probe_lhs && probe_lhs->type) {
                        TypePtr lhs_t = probe_lhs->type;
                        while (lhs_t
                               && lhs_t->kind == TypeKind::Reference) {
                            lhs_t = lhs_t->pointee;
                        }
                        if (lhs_t
                            && lhs_t->kind == TypeKind::Struct
                            && lhs_t->class_def) {
                            recv_cls = lhs_t->class_def;
                        }
                    }
                }
            }
            if (recv_cls) {
                // CB-183.d — when the RHS is a `nullptr` literal,
                // overload resolution picks the `operator=(nullptr_t)`
                // overload directly: it's an exact match. Without this
                // pre-check, the canonical-copy/move pair below would
                // be selected and `nullptr` would get materialised as
                // a class temporary via the `function(nullptr_t)`
                // converting ctor, which then binds to a Reference
                // param of the wrong overload. AST-level detection
                // because the IR param's `type` is null for
                // unresolved `nullptr_t` spellings (see CB-183.d
                // notes).
                if (n.children[1]
                    && n.children[1]->kind == NodeKind::NullPtrLit) {
                    for (Function* m : recv_cls->methods) {
                        if (!m || m->name != op_name
                            || m->owning_class != recv_cls) continue;
                        if (!m->ast_back) continue;
                        const Node& fn_ast = *m->ast_back;
                        if (fn_ast.children.size() < 3) continue;
                        const Node& pl = *fn_ast.children[2];
                        if (pl.kind != NodeKind::ParamList) continue;
                        const Node* first_pd = nullptr;
                        for (const auto& c : pl.children) {
                            if (c && c->kind == NodeKind::ParamDecl) {
                                first_pd = c.get();
                                break;
                            }
                        }
                        if (!first_pd || first_pd->children.empty()) continue;
                        const Node* pt = first_pd->children[0].get();
                        while (pt && pt->kind == NodeKind::QualifiedType
                               && !pt->children.empty()) {
                            pt = pt->children[0].get();
                        }
                        if (pt && pt->kind == NodeKind::NameRef
                            && pt->resolved_decl
                            && pt->resolved_decl->name == "nullptr_t") {
                            target = m;
                            break;
                        }
                    }
                    if (target) return target;
                }
                // CB-177 — when several same-arity assignment operators
                // are available on a class-template instance (the
                // canonical pair `(const A&) = delete` + `(T)` from
                // `std::atomic`, `std::unique_ptr`, …), `find_method`
                // can't disambiguate by name+arity alone and a wrong
                // pick lowers `a = rhs` as a Call into the deleted
                // overload, materialising `rhs` as an `A` via a
                // converting ctor that may not exist. Filter the
                // candidate set by exact RHS type match first: a
                // first-param type identical to the RHS needs no
                // user-defined conversion and outranks the
                // canonical-copy overload per [over.match.best].
                // `a = {b}` for an object `b` of the class assigns `b`.
                const Node& rhs_ast = object_in_list(*n.children[1], recv_cls);
                NodePtr rhs_t_ast = infer_type(rhs_ast, st_, current_scope_);
                TypePtr rhs_t = rhs_t_ast ? lower_type(*rhs_t_ast)
                                          : TypePtr{};
                if (rhs_t && rhs_t->kind == TypeKind::Reference)
                    rhs_t = rhs_t->pointee;
                // #1000 (round 2) — a CONDITIONAL right operand whose
                // arms `infer_type` cannot both spell (one arm is a
                // call whose argument has no inferable type, e.g.
                // `s_.substr(pos + 1)` with an untyped `pos`) leaves
                // `rhs_t` null, the exact-match pass below never runs,
                // and the #788 carve-out then reads "no user operator
                // takes this" and emits a memberwise `Assign` — a
                // BITWISE copy out of a temporary that is destroyed at
                // the end of the full expression. Recover the type
                // from the IR by lowering the operand speculatively,
                // the same trick #225/#788 already use two blocks
                // down. Narrowed to a conditional operand: every other
                // shape keeps the resolution it has today.
                if (!rhs_t && op_name == "operator=" && n.children[1]) {
                    const Node* cx = &rhs_ast;
                    while (cx && cx->kind == NodeKind::ParenExpr
                           && !cx->children.empty()) {
                        cx = cx->children[0].get();
                    }
                    if (cx && cx->kind == NodeKind::TernaryExpr) {
                        IrNodePtr probe = lower_expr(rhs_ast);
                        TypePtr pt = probe ? probe->type : TypePtr{};
                        while (pt && pt->kind == TypeKind::Reference)
                            pt = pt->pointee;
                        if (pt && pt->kind == TypeKind::Struct) rhs_t = pt;
                    }
                }
                // Value category of the RHS. The PARAMETER's form is
                // now on its type, but an ARGUMENT's value category
                // still is not carried by any IR node (#894), so it is
                // classified from the AST shape here — that is what
                // picks `const T&` over `T&&` for an lvalue operand.
                // NOT const since #1380: the recovery paths below
                // lower the operand speculatively, and a category the
                // AST could not name is READ BACK off that IR node
                // (`recovered_value_category`) before any tie-break
                // consumes it.
                int rhs_vc =
                    rhs_value_category(rhs_ast, rhs_t_ast.get());
                // The exact-parameter-match pass, as a callable: it
                // runs on the inferred type here and — #1089 round 2 —
                // on the type the #788 branch below RECOVERS by
                // speculative lowering, so a recovered same-class
                // operand meets the user-declared `operator=` pair
                // before it is declared an implicit copy.
                auto exact_pick = [&](TypePtr want_t) -> Function* {
                    std::vector<Function*> exact;
                    for (Function* m : recv_cls->methods) {
                        if (!m || m->name != op_name
                            || m->owning_class != recv_cls) continue;
                        if (m->params.size() != 2) continue;
                        const Variable* p = m->params[1].get();
                        if (!p || !p->type) continue;
                        TypePtr pt = p->type;
                        if (pt->kind == TypeKind::Reference) pt = pt->pointee;
                        if (pt == want_t) exact.push_back(m);
                    }
                    if (exact.size() == 1) {
                        // #2619 round 2 — the ONE candidate is a pick
                        // only when the operand can BIND its parameter:
                        // an lvalue never binds `X&&`, a const lvalue
                        // never binds `X&` ([dcl.init.ref]/5). Taking it
                        // unasked ran a user `operator=(X&&)` on a live
                        // lvalue (`b = b2`, and `b = d` with `D : B`)
                        // whose copy assignment [class.copy.assign]/2
                        // deletes. A refusal returns null: the site
                        // falls to the class's own assignment, where
                        // the deleted copy is reported.
                        Function* sem = nullptr;
                        const int sv = semantic_assign_pick(
                            exact, rhs_ast, want_t, &sem);
                        if (sv == 1) return sem;
                        if (sv == 2) return nullptr;
                        // The predicate is silent (an operand or a
                        // parameter it cannot type): the category rule
                        // of the pair tie-break below, on a KNOWN
                        // lvalue only — an unknown category keeps the
                        // candidate, as it always did.
                        if (rhs_vc == 1
                            && first_param_ref_kind(exact.front()) == 2) {
                            return nullptr;
                        }
                        return exact.front();
                    }
                    if (exact.size() > 1) {
                        // refbind S6 — the ONE predicate decides which
                        // of the pair binds the right operand
                        // (`semantic_assign_pick`): its refusals drop
                        // out, and of two that both bind the `T&&` one
                        // wins ([over.ics.rank]/3.2.3). That covers the
                        // implicitly-declared pair too (the veto reads
                        // the `const X&` / `X&&` the standard declares
                        // for it), which is nearly every multi-candidate
                        // pick this pass makes — a user-declared pair is
                        // pinned by the resolver and never gets here.
                        // Measured over unit tree_interp: 95 of 108
                        // picks decided by the predicate, every one the
                        // category rule below agreed with.
                        Function* sem = nullptr;
                        if (semantic_assign_pick(exact, rhs_ast,
                                                 want_t, &sem) == 1) {
                            return sem;
                        }
                        // KEPT for the picks the predicate is silent on
                        // (13 of the 108): an operand the semantic side
                        // cannot type, a by-value `operator=(X)`
                        // sibling, an `Unknown` verdict — e.g. std/
                        // variant's `__store_ = o.__store_`, a
                        // recursive `storage<Types...>` specialisation
                        // whose referent the predicate reads as opaque.
                        // The canonical `const T&` + `T&&` pair: both
                        // "exactly" match after the IR peel, so pick
                        // the one ordinary overload resolution would —
                        // `T&&` for an rvalue RHS, `T&` for an lvalue.
                        // A rvalue with no `T&&` overload finds
                        // nothing here and falls through to the
                        // tie-break below, where `const T&` (which
                        // does bind an rvalue) wins. An UNKNOWN
                        // category (0 — a call result, a class
                        // subscript) reads as an lvalue here, the
                        // same default the tie-break below has always
                        // applied to it (#1089 round 2): before, such
                        // an operand fell out of this pass and the
                        // tie-break chose `const T&` for it anyway.
                        //
                        // #1050 r2 — a CONST rvalue binds only `const
                        // T&` ([dcl.init.ref]/5), so it seeks the copy
                        // form exactly as an lvalue does.
                        const int want =
                            rhs_category_with_cv(rhs_vc == 2, rhs_ast)
                                    == AssignRhsCategory::Rvalue
                                ? 2 : 1;
                        Function* pick = nullptr;
                        bool pick_ambig = false;
                        for (Function* m : exact) {
                            if (first_param_ref_kind(m) != want) continue;
                            if (pick) pick_ambig = true;
                            else pick = m;
                        }
                        if (pick && !pick_ambig) return pick;
                    }
                    return nullptr;
                };
                if (rhs_t) target = exact_pick(rhs_t);
                // #788 — a SAME-CLASS right operand that no user-declared
                // `operator=` takes (the exact-match pass above found
                // nothing) gets the IMPLICIT copy / move assignment —
                // a memberwise `Assign`, which the caller emits when
                // there is no target. `find_method` below would hand
                // back the only user operator regardless of its
                // parameter type: `operator=(int)` was taken for
                // `a = b`, and for `a = (b = 5)`, whose right operand
                // is the `S&` the inner call returns — so the chain
                // silently assigned nothing to `a`. The right operand's
                // type is recovered by speculative lowering when
                // `infer_type` had no answer (an unpinned inner
                // assignment), the same trick #225 uses below.
                if (!target && op_name == "operator=") {
                    TypePtr same_t = rhs_t;
                    const bool recovered = !same_t;
                    if (!same_t) {
                        IrNodePtr probe_rhs = lower_expr(rhs_ast);
                        // #1380 — the same lowering that recovers the
                        // TYPE also names the value CATEGORY of a call
                        // operand `infer_type` could not type. Read it
                        // BEFORE the Reference peel below throws the
                        // `&&` away: `exact_pick` is about to break the
                        // `const T&` / `T&&` tie with it, and an
                        // unknown category there means the DELETED copy
                        // assignment of a move-only class wins.
                        if (rhs_vc == 0) {
                            rhs_vc = recovered_value_category(
                                rhs_ast, probe_rhs.get());
                        }
                        same_t = probe_rhs ? probe_rhs->type : TypePtr{};
                        while (same_t && same_t->kind == TypeKind::Reference)
                            same_t = same_t->pointee;
                    }
                    if (same_t && same_t->kind == TypeKind::Struct
                        && same_t->class_def == recv_cls) {
                        // #1089 round 2 — a RECOVERED same-class type
                        // never met the exact-match pass above (it
                        // runs on `rhs_t` only), so a class with a
                        // user `operator=(const T&)` / `(T&&)` pair
                        // was declared an implicit copy and bitwise-
                        // assigned: `std::string& out; out = v[0];`
                        // shared the destroyed local's buffer (HEAP_
                        // POISON trap; found by the round-1 review).
                        // The user pair wins when it takes the class.
                        if (recovered) {
                            if (Function* pick = exact_pick(same_t)) {
                                target = pick;
                            } else {
                                return nullptr;
                            }
                        } else {
                            return nullptr;
                        }
                    } else if (same_t && same_t->kind == TypeKind::Struct
                               && same_t->class_def
                               && callable_select::class_is_base_of(
                                      recv_cls, same_t->class_def)) {
                        // #2619 — a right operand of a class DERIVED
                        // from the receiver's that no user operator
                        // takes as written (`exact_pick` above, on
                        // its own class) reaches the receiver's own
                        // `const X&` / `X&&` by a derived-to-base
                        // binding: the user copy/move pair when the
                        // class declares one, else the implicit pair
                        // (synthesized, or the memberwise `Assign`
                        // for a null target). `pick_implicit_
                        // assignment` already left such a site
                        // unpinned when that pair wins; `find_method`
                        // below would run `operator=(int)` with the
                        // derived object as its `int`.
                        if (recovered) {
                            if (Function* pick = exact_pick(same_t)) {
                                return pick;
                            }
                        }
                        if (Function* pick = exact_pick(
                                module_->types.struct_of(recv_cls))) {
                            target = pick;
                        } else {
                            return nullptr;
                        }
                    }
                }
                // The class's own assignment when the resolver's comparison
                // says it is the function `x = y` calls: no declared
                // `operator=` is viable and the implicit copy / move
                // assignment is, through a conversion function of the right
                // operand's class (`h = g.h` with `coroutine_handle<P>::
                // operator coroutine_handle<>()`) or a converting
                // constructor (#2785) — the null target, whose arm converts
                // the operand. `find_method` below would hand back the only
                // user operator whatever its parameter: `operator=(nullptr_t)`
                // ran with the handle as its argument and nulled `h`. The
                // comparison needs the right operand's type, which a
                // body-block local does not have in the binding pass (the
                // #1089 note below): such a site is left to lowering.
                if (!target && op_name == "operator=") {
                    if (binding_pass_ && !rhs_t) return nullptr;
                    const ImplicitAssignmentPick implicit =
                        select_implicit_assignment(n, st_, current_scope_);
                    if (implicit.kind != ImplicitAssignmentPick::None) {
                        // Its synthesized body when the class has one (a
                        // non-trivial assignment: a base's or a member's
                        // user operator runs in it), else the null target.
                        const bool move = implicit.kind == ImplicitAssignmentPick::Move;
                        for (Function* fn : recv_cls->methods) {
                            if (!fn || !fn->implicitly_declared || fn->name != op_name
                                || fn->owning_class != recv_cls || fn->params.size() != 2
                                || !fn->params[1] || !fn->params[1]->type) continue;
                            const TypePtr type = fn->params[1]->type;
                            if (type->kind == TypeKind::Reference
                                && type->ref_is_rvalue == move)
                                return fn;
                        }
                        return nullptr;
                    }
                }
                bool ambig = false;
                if (!target)
                    target = find_method(recv_cls, op_name, ambig,
                                          operand_receiver_is_const(n),
                                          /*call_arg_count=*/1);
                // [class.copy.assign]/2,/8 + [class.member.lookup]:
                // every class declares its own copy assignment
                // (implicitly when the user wrote none), so lookup of
                // `operator=` stops at the receiver's class and hides
                // every base `operator=`; a base's reaches it only
                // through a member using-declaration. The name search
                // above walks the inherited tier when the class wrote
                // no `operator=`, so `d = 3` with a base
                // `operator=(int)` ran the base operator on D's base
                // subobject. Drop such a pick: the site falls to the
                // class's own assignment, which converts the right
                // operand to a D temporary (a converting constructor)
                // or reports that nothing converts it.
                if (target && op_name == "operator="
                    && target->owning_class
                    && target->owning_class != recv_cls
                    && callable_select::count_member_using_decls(
                           recv_cls, "operator=") == 0) {
                    target = nullptr;
                    ambig = false;
                }
                // `infer_type` has no case for a class-typed subscript
                // whose `operator[]` the resolver didn't pin (`s[i]` on
                // a `basic_string`), so `rhs_t` above stayed null, the
                // exact-RHS filter never ran, and the ref-kind tie-break
                // below would blindly take the first `const T&`
                // overload — routing `r += s[i]` (a `CharT` arg)
                // through `operator+=(const basic_string&)` and
                // corrupting at runtime (#225). Recover the RHS's type
                // by lowering it speculatively — the same trick the LHS
                // recovery paths use — and retry the exact match. Gated
                // on the ambiguous-and-untyped case so typed call sites
                // keep their existing (cheaper) resolution.
                if (!target && ambig && !rhs_t) {
                    IrNodePtr probe_rhs = lower_expr(rhs_ast);
                    // #1380 — same recovery as the #788 branch above,
                    // for the benefit of the ref-kind tie-break that
                    // follows this exact-match retry.
                    if (rhs_vc == 0) {
                        rhs_vc = recovered_value_category(
                            rhs_ast, probe_rhs.get());
                    }
                    TypePtr prt = probe_rhs ? probe_rhs->type : TypePtr{};
                    while (prt && prt->kind == TypeKind::Reference)
                        prt = prt->pointee;
                    if (prt) {
                        Function* pick = nullptr;
                        bool pick_ambig = false;
                        for (Function* m : recv_cls->methods) {
                            if (!m || m->name != op_name
                                || m->owning_class != recv_cls) continue;
                            if (m->params.size() != 2) continue;
                            const Variable* p = m->params[1].get();
                            if (!p || !p->type) continue;
                            TypePtr pt = p->type;
                            if (pt->kind == TypeKind::Reference)
                                pt = pt->pointee;
                            if (pt != prt) continue;
                            if (pick) pick_ambig = true;
                            else pick = m;
                        }
                        if (pick && !pick_ambig) target = pick;
                    }
                }
                // Lvalue-vs-rvalue tie-break for assignment-class
                // operators that overload on `const T&` and
                // `T&&` (the canonical output-iterator shape —
                // `back_insert_iterator::operator=(const __vt&)`
                // + `operator=(__vt&&)`). `find_method` flags the
                // pair as ambiguous because no argument-type
                // match runs there; cpplet's IR doesn't model
                // rvalue-vs-lvalue references separately either,
                // so the tie-break runs at the AST level: walk
                // the class's matching-name methods and pick the
                // one whose ParamDecl's first param type is a
                // `ReferenceType` with the wanted `punct_id`.
                // An rvalue RHS wants `LogicalAnd` (`T&&`); every
                // other RHS — and an rvalue whose class has no
                // `T&&` overload — falls back to `Amp` (`T&`),
                // which is what ordinary overload resolution
                // picks for an lvalue and the only viable
                // candidate otherwise (#435).
                if (!target && ambig) {
                    // #1089 — this pick is BLIND when the right
                    // operand's type is unknown: `out += text` with
                    // `std::string& out` a parameter and
                    // `std::string_view text` a body-block LOCAL had
                    // no `rhs_t` in the binding pass (the local is not
                    // in scope there), the exact-match pass never ran,
                    // and the first `const T&` overload —
                    // `operator+=(const basic_string&)`, reachable
                    // only through the EXPLICIT `basic_string(
                    // string_view)` ctor — was memoised in
                    // `callsite_target_` and trusted at lowering time,
                    // where the same resolver (scope and `var_map_`
                    // both right) picks the exact
                    // `operator+=(basic_string_view)`. A guess made for
                    // lack of the operand's type is not a binding:
                    // leave the site unbound and let lowering resolve
                    // it. At lowering time an untyped operand still
                    // takes the tie-break below, unchanged.
                    if (binding_pass_ && !rhs_t) return nullptr;
                    // #1050 r2 — a const rvalue seeks `const T&` (see
                    // `exact_pick`).
                    const int want =
                        rhs_category_with_cv(rhs_vc == 2, rhs_ast)
                                == AssignRhsCategory::Rvalue
                            ? 2 : 1;
                    // refbind S6 — whether a candidate's reference
                    // parameter can bind the operand at all is the
                    // ONE predicate's answer: a candidate it refuses is
                    // skipped. The category SEEK below is KEPT: it is
                    // the ranking of a `const T&` against a `T&&` for
                    // an operand no candidate matched exactly, and it
                    // mostly runs on an operand nobody could type
                    // (#225's `r += s[i]`, #1089) — 12 of the 19 unit
                    // tree_interp sites, where the predicate cannot be
                    // asked. It never chose a refused candidate there.
                    const std::vector<TypePtr> tie_types{rhs_t};
                    const SemanticBindingVeto tie_veto = binding_veto(
                        {&rhs_ast}, {nullptr},
                        InitCategory::AsWritten, &tie_types);
                    for (int pass = 0; pass < 2 && !target; ++pass) {
                        const int seek = pass == 0 ? want : 1;
                        if (pass == 1 && seek == want) break;
                        for (Function* m : recv_cls->methods) {
                            if (!m || m->name != op_name) continue;
                            if (m->owning_class != recv_cls) continue;
                            if (first_param_ref_kind(m) != seek) continue;
                            if (m->params.size() == 2
                                && tie_veto.answer(*m, 0, 1)
                                       == callable_select::BindingAnswer::
                                              Refuses) {
                                continue;
                            }
                            target = m;
                            break;
                        }
                    }
                }
            }
        }
    }
    if (n.resolved_decl && n.resolved_decl->ast_node) {
        auto it = fn_ast_to_ir_.find(NodeKey{n.resolved_decl->ast_node});
        if (it != fn_ast_to_ir_.end()) {
            target = it->second;
        }
        // Friend operator defined inside a class template: the
        // resolver pinned the primary template's friend decl, but
        // the IR holds the instantiated copy under a different
        // ast_node. The instantiated friend has no owning class
        // (it's collected as a free function from the instance's
        // body). Search module_->functions by name and a first-
        // param-class match against the LHS receiver. CB-84.
        // #984 — the rescue below matches a FREE two-parameter
        // `operator@` on name + first-parameter class alone, so a
        // class template carrying BOTH a member `operator==(const
        // Box&) const` and a hidden friend `operator==(const Box&,
        // int)` bound `Box<int> == Box<int>` to the FRIEND: the
        // instantiated friend is a free function named `operator==`
        // with two params whose first is `const Box<int>&`, which is
        // everything the match asked for, while the resolver had
        // correctly pinned the MEMBER (whose instance copy the CB-40
        // block further down finds). The two forms are told apart by
        // what the PINNED declaration itself declares: a free
        // operator writes both operands, a member writes only the
        // right-hand one. So refuse the free rescue whenever the pin's
        // own parameter list is known and is not the two-operand form;
        // an unknown shape keeps the pre-#984 behaviour.
        auto pinned_declares_two_params = [](const Declaration& d) -> int {
            const Node* a = d.ast_node;
            if (!a || a->children.size() < 3 || !a->children[2]) return -1;
            const Node& pl = *a->children[2];
            if (pl.kind != NodeKind::ParamList) return -1;
            int count = 0;
            for (const auto& c : pl.children) {
                if (c && c->kind == NodeKind::ParamDecl) ++count;
            }
            return count;
        };
        if (!target) {
            const int pinned_arity = pinned_declares_two_params(*n.resolved_decl);
            if (pinned_arity >= 0 && pinned_arity != 2) {
                // A member pin (one explicit operand) — leave it to
                // the CB-40 instance-method rescue below.
                goto after_friend_rescue;
            }
            NodePtr recv_t = infer_type(*n.children[0], st_,
                                         current_scope_);
            Class* lhs_cls = nullptr;
            if (recv_t) {
                const Node* probe = recv_t.get();
                while (probe
                       && (probe->kind == NodeKind::ReferenceType
                            || probe->kind == NodeKind::QualifiedType)) {
                    if (probe->children.empty() || !probe->children[0]) {
                        probe = nullptr;
                        break;
                    }
                    probe = probe->children[0].get();
                }
                if (probe) {
                    TypePtr recv_irt = lower_type(*probe);
                    if (recv_irt && recv_irt->kind == TypeKind::Struct) {
                        lhs_cls = recv_irt->class_def;
                    }
                }
            }
            if (lhs_cls) {
                std::string_view fn_name = n.resolved_decl->name;
                for (Function* fn : module_->functions_named(nullptr, fn_name)) {
                    // A free operator used in a binary position takes
                    // exactly two parameters. Without this check a free
                    // *unary* `operator-` / `operator*` / `operator&`
                    // over the same class matches on name + first param
                    // alone and gets called for `a - b`, dropping the
                    // RHS and running the wrong body (#436).
                    if (fn->params.size() != 2) continue;
                    const Variable* p0 = fn->params.front().get();
                    if (!p0 || !p0->type) continue;
                    TypePtr pt = p0->type;
                    while (pt
                           && (pt->kind == TypeKind::Reference
                                || pt->kind == TypeKind::Pointer)) {
                        pt = pt->pointee;
                    }
                    if (pt && pt->kind == TypeKind::Struct
                        && pt->class_def == lhs_cls) {
                        target = fn;
                        break;
                    }
                }
            }
        }
    after_friend_rescue:
        if (!target && n.resolved_decl->owning_scope
                && n.resolved_decl->owning_scope->kind
                        == ScopeKind::Class) {
            // Picker pinned the primary template's member
            // operator overload (e.g. `vector<T,A>::operator=`);
            // the lowerer holds the instance's method under a
            // different ast_node. Find it via the LHS receiver's
            // instance class. CB-40.
            NodePtr recv_t = infer_type(*n.children[0], st_,
                                          current_scope_);
            Class* recv_cls = nullptr;
            if (recv_t) {
                const Node* probe = recv_t.get();
                while (probe
                       && (probe->kind == NodeKind::ReferenceType
                            || probe->kind == NodeKind::QualifiedType)) {
                    if (probe->children.empty() || !probe->children[0]) {
                        probe = nullptr;
                        break;
                    }
                    probe = probe->children[0].get();
                }
                if (probe) {
                    TypePtr recv_irt = lower_type(*probe);
                    recv_cls = (recv_irt
                        && recv_irt->kind == TypeKind::Struct)
                            ? recv_irt->class_def : nullptr;
                }
            }
            // CB-76 follow-on: `infer_type` may return a
            // ReferenceType wrapping a bare NameRef for the
            // primary template (e.g.
            // `back_insert_iterator&` from the primary
            // `operator*()` return spelling), which
            // `lower_type` cannot resolve to a concrete IR
            // Class — the primary doesn't have one. Recover by
            // speculatively lowering the LHS as IR (the
            // operator-call chain produces a Reference whose
            // pointee IS the concrete instance class). Same
            // shape gate as the `!n.resolved_decl` fallback —
            // UnaryOp / CallExpr only, so plain `x = y` or
            // `arr[i] = y` paths don't lower the LHS twice.
            if (!recv_cls) {
                const Node& lhs_ast = *n.children[0];
                const bool chain_shape =
                    lhs_ast.kind == NodeKind::UnaryOp
                    || lhs_ast.kind == NodeKind::CallExpr
                    // CB-112: nested proxy `operator=` via subscript.
                    // `v[i] = x` where `operator[]` returns a class
                    // proxy by value lands here with LHS as a
                    // `SubscriptExpr` whose IR lowering produces a
                    // `Call(operator[], …)` with a Struct return type.
                    // The original chain_shape gate excluded
                    // SubscriptExpr; including it lets the speculative
                    // LHS lowering recover the proxy's class so
                    // find_method can dispatch its `operator=` body.
                    || lhs_ast.kind == NodeKind::SubscriptExpr;
                if (chain_shape) {
                    IrNodePtr probe_lhs = lower_expr(lhs_ast);
                    if (probe_lhs && probe_lhs->type) {
                        TypePtr lhs_t = probe_lhs->type;
                        while (lhs_t
                               && (lhs_t->kind == TypeKind::Reference
                                    || lhs_t->kind == TypeKind::Pointer)) {
                            lhs_t = lhs_t->pointee;
                        }
                        if (lhs_t
                            && lhs_t->kind == TypeKind::Struct
                            && lhs_t->class_def) {
                            recv_cls = lhs_t->class_def;
                        }
                    }
                }
            }
            {
                if (recv_cls) {
                        std::string_view m_name =
                            n.resolved_decl->name;
                        bool ambig = false;
                        int call_arg_count =
                            static_cast<int>(n.children.size()) - 1;
                        // #1515 — the instance method CLONED from the
                        // pinned declaration, when there is one, is the
                        // answer: `find_method` below matches on name
                        // and arity, and its shape tie-break cannot tell
                        // `operator<<(bool)` from `(int)` / `(double)`.
                        if (n.resolved_decl->ast_node) {
                            target = method_cloned_from(
                                recv_cls, m_name, *n.resolved_decl->ast_node);
                        }
                        if (!target) {
                            target = find_method(recv_cls, m_name, ambig,
                                                  operand_receiver_is_const(n),
                                                  call_arg_count);
                        }
                        if (!target && ambig
                            && n.resolved_decl->ast_node) {
                            // Disambiguate by primary's chosen
                            // first user-param shape (lvalue vs
                            // rvalue ref, const-vs-non, plain
                            // vs templated). Each candidate
                            // method's `ast_back` is the
                            // instantiator's clone — its first
                            // user-param's ReferenceType punct_id
                            // and child shape mirror the primary.
                            const Node* primary_pl = nullptr;
                            const Node& pdn = *n.resolved_decl->ast_node;
                            if ((pdn.kind == NodeKind::FuncDef
                                  || pdn.kind == NodeKind::FuncDecl)
                                && pdn.children.size() >= 3
                                && pdn.children[2]
                                && pdn.children[2]->kind == NodeKind::ParamList) {
                                primary_pl = pdn.children[2].get();
                            }
                            const Node* primary_p0 = nullptr;
                            if (primary_pl) {
                                for (const auto& pd : primary_pl->children) {
                                    if (pd && pd->kind == NodeKind::ParamDecl) {
                                        if (!pd->children.empty()) {
                                            primary_p0 = pd->children[0].get();
                                        }
                                        break;
                                    }
                                }
                            }
                            auto ref_kind = [](const Node* t) -> int {
                                if (!t) return -1;
                                if (t->kind != NodeKind::ReferenceType) return 0;
                                return (t->punct_id == PunctuatorId::LogicalAnd) ? 2 : 1;
                            };
                            auto param_under_ref =
                                [](const Node* t) -> const Node* {
                                if (!t) return nullptr;
                                if (t->kind != NodeKind::ReferenceType) return t;
                                return t->children.empty() ? nullptr
                                                            : t->children[0].get();
                            };
                            auto is_const_qual = [](const Node* t) -> bool {
                                return t
                                    && t->kind == NodeKind::QualifiedType
                                    && t->keyword_id == KeywordId::Const;
                            };
                            const int primary_rk = ref_kind(primary_p0);
                            const Node* primary_under = param_under_ref(primary_p0);
                            const bool primary_const = is_const_qual(primary_under);
                            // The ref-kind + const test alone can't tell
                            // `operator+=(const CharT*)` from
                            // `operator+=(CharT)` — both are non-reference,
                            // non-const at the top level — so whichever
                            // overload was declared first won and
                            // `s += s[i]` (a `CharT` arg) routed through the
                            // pointer overload (#225). Pass 0 additionally
                            // requires the full declarator shape to match
                            // the primary's; pass 1 is the historical loose
                            // test, kept as a fallback for the shapes where
                            // substitution rewrote the clone's spelling
                            // (`T` deduced to `char*`, …).
                            const std::string primary_shape =
                                declarator_shape(primary_p0);
                            for (int pass = 0; pass < 2 && !target; ++pass) {
                                for (Function* m : recv_cls->methods) {
                                    if (m->name != m_name) continue;
                                    if (m->owning_class != recv_cls) continue;
                                    if (!m->ast_back) continue;
                                    const Node& mn = *m->ast_back;
                                    if (mn.children.size() < 3
                                        || !mn.children[2]
                                        || mn.children[2]->kind != NodeKind::ParamList)
                                        continue;
                                    const Node* cand_p0 = nullptr;
                                    for (const auto& pd : mn.children[2]->children) {
                                        if (pd && pd->kind == NodeKind::ParamDecl) {
                                            if (!pd->children.empty()) {
                                                cand_p0 = pd->children[0].get();
                                            }
                                            break;
                                        }
                                    }
                                    if (ref_kind(cand_p0) != primary_rk) continue;
                                    const Node* cand_under = param_under_ref(cand_p0);
                                    if (is_const_qual(cand_under) != primary_const)
                                        continue;
                                    if (pass == 0
                                        && declarator_shape(cand_p0) != primary_shape)
                                        continue;
                                    target = m;
                                    break;
                                }
                            }
                        }
                    }
                }
        }
    }
    // #1239 — a member binary operator takes the LHS as its implicit
    // object argument (arity 1: the RHS is the only explicit param).
    // #1447 — and then the CB-167 reunion, exactly as `resolve_callee`
    // ends: an operator DECLARED in its namespace and DEFINED out of
    // line (`namespace ns { P operator+(P, P); }` + `ns::P ns::
    // operator+(…) { … }`) is two `ir::Function`s, the resolver pins
    // the body-less one, and `x + y` emitted a `Call` to it — "function
    // 'operator+' has no body". Ordinary calls have redirected since
    // CB-167; only the operator binders never did.
    return prefer_definition_over_declaration(
        narrow_op_target_to_const_receiver(target, n,
                                           /*call_arg_count=*/1));
}

// #647 — [class.copy.assign]/1 + [over.match.oper]/3: a class's OWN
// copy/move assignment operator, implicitly declared whenever the
// user wrote none, HIDES every base-class `operator=`. The AST
// resolver only ever sees user-WRITTEN declarations, so for
// `D d1, d2; d1 = d2;` where `D : B` declares no `operator=` but `B`
// provides one, it pins B's. Calling that assigns the B subobject and
// silently leaves D's own members stale (the repro returned x=40,
// y=0 instead of 40/2). The memberwise `D::operator=` that
// `synthesize_implicit_constructors` builds — base-subobject call
// plus per-member assign, #470 — is the target the standard names;
// redirect to it here, after every recovery path above has had its
// say.
//
// Deliberately narrow. Only a plain `=` whose RHS is the SAME class
// as the receiver is redirected: `d = b` with a B-typed RHS is not a
// copy-assignment of D (D's implicit `operator=(const D&)` isn't
// viable for it) and must keep the base operator. When the derived
// class has no own `operator=` — the implicit one was suppressed or
// deleted, so synthesis produced nothing — the target is left alone.
Function* Lowerer::redirect_to_own_assign(const Node& n, Function* target) {
    if (!target || n.punct_id != PunctuatorId::Assign) return target;
    if (n.children.size() < 2 || !n.children[0] || !n.children[1]) return target;
    Class* base_cls = target->owning_class;
    if (!base_cls) return target;
    auto class_from = [&](const Node* probe) -> Class* {
        while (probe && (probe->kind == NodeKind::ReferenceType
                          || probe->kind == NodeKind::QualifiedType)) {
            if (probe->children.empty() || !probe->children[0]) return nullptr;
            probe = probe->children[0].get();
        }
        if (!probe) return nullptr;
        TypePtr irt = lower_type(*probe);
        return (irt && irt->kind == TypeKind::Struct) ? irt->class_def
                                                      : nullptr;
    };
    // Type inference, requires expressions and execution share the same
    // implicit-vs-template comparison. Lowering only maps its winner to
    // the already-synthesized special-member body.
    const auto implicit = pick_implicit_assignment(n, n.resolved_decl, st_, current_scope_);
    if (implicit.kind != ImplicitAssignmentPick::None) {
        const bool move = implicit.kind == ImplicitAssignmentPick::Move;
        for (Function* fn : base_cls->methods) {
            if (!fn || !fn->implicitly_declared || fn->name != "operator="
                || fn->owning_class != base_cls || fn->params.size() != 2
                || !fn->params[1] || !fn->params[1]->type) continue;
            const TypePtr type = fn->params[1]->type;
            if (type->kind == TypeKind::Reference && type->ref_is_rvalue == move)
                return fn;
        }
    }
    // Keep the established by-value fallback for unsupported special-member
    // models (constraints, ref qualifiers, access privileges). It consumes
    // the actual IR special members and makes no new semantic verdict.
    const Declaration* primary = n.resolved_decl ? n.resolved_decl->specialization_of : nullptr;
    if (!implicit.known && primary && primary->is_template && target->params.size() == 2
        && target->params[1] && target->params[1]->type
        && target->params[1]->type->kind == TypeKind::Struct
        && target->params[1]->type->class_def == base_cls) {
        NodePtr lhs = infer_type(*n.children[0], st_, current_scope_);
        NodePtr rhs = infer_type(*n.children[1], st_, current_scope_);
        if (lhs && rhs && class_from(lhs.get()) == base_cls && class_from(rhs.get()) == base_cls
            && !value_category::is_cv_qualified_type(lhs.get(), KeywordId::Const, {})
            && !value_category::is_cv_qualified_type(lhs.get(), KeywordId::Volatile, {})) {
            std::vector<Function*> implicit;
            for (Function* fn : base_cls->methods)
                if (fn && fn->implicitly_declared && fn->name == "operator="
                    && fn->owning_class == base_cls) implicit.push_back(fn);
            Function* selected = nullptr;
            if (semantic_assign_pick(implicit, *n.children[1], module_->types.struct_of(base_cls),
                                     &selected) == 1) return selected;
        }
    }
    if (target->name != "operator=") return target;
    // Cheap pre-gate: the redirect can only fire when the pinned
    // operator's class is used as a base somewhere in the module.
    // Keeps the two `infer_type` probes below off every ordinary
    // `a = b` on a class that nothing derives from.
    bool is_a_base = false;
    for (const auto& c : module_->classes) {
        if (!c || c.get() == base_cls) continue;
        for (Class* b : c->bases) {
            if (b == base_cls) { is_a_base = true; break; }
        }
        if (is_a_base) break;
        for (Class* b : c->virtual_subobjects) {
            if (b == base_cls) { is_a_base = true; break; }
        }
        if (is_a_base) break;
    }
    if (!is_a_base) return target;

    NodePtr lhs_t = infer_type(*n.children[0], st_, current_scope_);
    Class* recv_cls = lhs_t ? class_from(lhs_t.get()) : nullptr;
    if (!recv_cls || recv_cls == base_cls) return target;
    NodePtr rhs_t = infer_type(*n.children[1], st_, current_scope_);
    if (!rhs_t || class_from(rhs_t.get()) != recv_cls) return target;

    // `base_cls` must really sit above the receiver — a same-named
    // operator on an unrelated class is not a hiding relationship.
    bool derived = false;
    {
        std::vector<Class*> work{recv_cls};
        std::vector<Class*> seen;
        for (std::size_t i = 0; i < work.size() && !derived; ++i) {
            Class* c = work[i];
            if (!c) continue;
            bool dup = false;
            for (Class* s : seen) {
                if (s == c) { dup = true; break; }
            }
            if (dup) continue;
            seen.push_back(c);
            if (c == base_cls) { derived = true; break; }
            for (Class* b : c->bases) {
                if (b) work.push_back(b);
            }
            for (Class* b : c->virtual_subobjects) {
                if (b) work.push_back(b);
            }
        }
    }
    if (!derived) return target;

    // The receiver's own reference-taking `operator=` of its own class
    // — the implicitly-declared `const D&` / `D&&` pair (a user-declared
    // one would have been pinned by the resolver, not the base's).
    std::vector<Function*> own;
    for (Function* m : recv_cls->methods) {
        if (!m || m->owning_class != recv_cls) continue;
        if (m->name != "operator=") continue;
        if (m->params.size() != 2 || !m->params[1]
            || !m->params[1]->type) continue;
        TypePtr pt = m->params[1]->type;
        if (pt->kind != TypeKind::Reference) continue;
        pt = pt->pointee;
        if (!pt || pt->kind != TypeKind::Struct
            || pt->class_def != recv_cls) continue;
        own.push_back(m);
    }
    // refbind S6 — which of them binds the right operand is the ONE
    // predicate's answer (`semantic_assign_pick`, which reads the
    // parameter the standard declares for an implicit member). Census
    // over unit tree_interp: all 8 redirects decided by it, each the
    // pick the category rule below makes.
    Function* sem = nullptr;
    if (semantic_assign_pick(own, *n.children[1],
                             module_->types.struct_of(recv_cls), &sem)
        == 1) {
        return sem;
    }
    // KEPT for an operand the predicate is silent on (one the semantic
    // side cannot type, an `Unknown` verdict): the historical category
    // rule. #1050 r2 — a const rvalue selects the copy operator.
    const Node& rhs_ast = object_in_list(*n.children[1], recv_cls);
    const int want =
        rhs_category_with_cv(rhs_value_category(rhs_ast, rhs_t.get()) == 2, rhs_ast) == AssignRhsCategory::Rvalue
            ? 2 : 1;
    Function* pick = nullptr;
    Function* fallback = nullptr;
    for (Function* m : own) {
        const int rk = first_param_ref_kind(m);
        if (rk == want) { pick = m; break; }
        if (rk == 1 && !fallback) fallback = m;
    }
    if (!pick) pick = fallback;
    return pick ? pick : target;
}

// Two-pass refactor (slice 2 — CallExpr with NameRef /
// QualifiedName / TemplateId callee). Resolves a "free call"
// (free function, static-resolved member call, template
// instance call) to its IR `Function*`. Returns nullptr when
// the callee doesn't name a function (variable of fn-pointer
// type, callable object, class type / functional cast,
// builtin functional cast, etc.) — the caller's downstream
// branches handle those.
//
// Extracted from `lower_call_expr` so the same resolution can
// run in the binding pass (`bind_callsites_in_body`).
// #639 — the class a bare-name qualifier `B` of `B::f()` names inside a
// member body: the enclosing class or one of its transitive bases,
// breadth-first, first name match. Declaration in lower_internal.h.
// A template-id qualifier (`TB<T>::f()`) is `class_for_qualifier`'s.
Class* Lowerer::qualifier_class_of_this(const Node& qual) {
    if (!current_class_) return nullptr;
    if (qual.kind != NodeKind::NameRef) {
        Class* c = class_for_qualifier(qual);
        if (!c || c == current_class_) return c;
        std::vector<std::size_t> path;
        bool ambiguous = false;
        return path_to_subobject(current_class_, c, path, ambiguous)
            ? c : nullptr;
    }
    if (qual.text.empty()) return nullptr;
    std::vector<Class*> work{current_class_};
    std::vector<Class*> seen;
    for (std::size_t i = 0; i < work.size(); ++i) {
        Class* c = work[i];
        if (!c) continue;
        bool dup = false;
        for (Class* s : seen) {
            if (s == c) { dup = true; break; }
        }
        if (dup) continue;
        seen.push_back(c);
        // #1037 — `qual.text` is the bare name the source wrote
        // (`B::f()`); `Class::name` carries the owner prefix since A6.
        if (c->leaf == qual.text) return c;
        for (Class* b : c->bases) {
            if (b) work.push_back(b);
        }
    }
    return nullptr;
}

Function* Lowerer::resolve_call_target_free(const Node& n, const Node& callee) {
    const Node* name_node = (callee.kind == NodeKind::NameRef)
        ? &callee
        : (callee.children.empty()
            ? nullptr
            : (callee.kind == NodeKind::QualifiedName
                ? callee.children.back().get()
                : callee.children[0].get()));
    const Declaration* resolved = callee.resolved_decl;
    if (!resolved && name_node) resolved = name_node->resolved_decl;
    Function* target = nullptr;
    if (resolved && resolved->ast_node) {
        auto it = fn_ast_to_ir_.find(NodeKey{resolved->ast_node});
        if (it != fn_ast_to_ir_.end()) target = it->second;
    }
    // #639 — a CLASS-qualified callee inside a member body
    // (`B::f()` in `D::f`) must resolve inside THAT class, not in
    // the enclosing scope. The leaf `f` of the QualifiedName carries
    // no `resolved_decl`, so without this the bare-name fallback
    // below re-looks-up `f` from `current_scope_`, finds the
    // *derived* override, and the extend-the-base idiom
    // `return B::f() + 2;` becomes unbounded self-recursion (the
    // interpreter hangs). Restricted to a qualifier naming the
    // enclosing class or one of its bases: that is exactly the set
    // of qualifiers this shape admits, and it keeps every other
    // QualifiedName callee (`ns::f()`, `Trait<T>::get()`) on the
    // ordinary route. `class_for_qualifier` is not usable here — the
    // class name is shadowed in ordinary lookup by the destructor
    // Declaration, which scope_builder registers under the bare
    // class name (scope_builder.cpp:396).
    //
    // Set once the qualifier is resolved to a class that has no such
    // member ([basic.lookup.qual]/1: the member is looked up THERE):
    // the #543 enclosing-class re-pick at the end must then not run
    // (#2640, below, for a template-id qualifier; wave d08 for this
    // branch — `IB::f(0)` with no `IB::f` was bound to the caller's own
    // `ID::f`, and `IB::operator=(o)` inside `ID::operator=` to itself,
    // a self-call without bound).
    bool qualifier_class_found = false;
    if (!target && callee.kind == NodeKind::QualifiedName
        && callee.children.size() >= 2 && name_node
        && name_node->kind == NodeKind::NameRef && current_class_) {
        const Node* qual = callee.children[callee.children.size() - 2].get();
        Class* qcls = (qual && qual->kind == NodeKind::NameRef)
            ? qualifier_class_of_this(*qual) : nullptr;
        // Wave d08 (#1452) — `B::operator=(o)` the resolver left
        // unpinned names B's IMPLICITLY-declared copy / move assignment
        // (it pins any user-declared `operator=` it selects): a by-name
        // pick here would take whatever one-parameter `operator=` B or
        // one of ITS bases declares (`operator=(int)` for a `const D&`
        // argument), or tie B's synthesized pair. `lower_call_expr`
        // lowers the implicit one through `class_assign_op`.
        if (qcls && name_node->text == "operator=") {
            qualifier_class_found = true;
            qcls = nullptr;
        }
        if (qcls) {
            int argc = -1;
            if (n.children.size() >= 2 && n.children[1]
                && n.children[1]->kind == NodeKind::ArgList) {
                argc = static_cast<int>(n.children[1]->children.size());
            }
            bool ambig = false;
            Function* m = callable_select::find_method(
                qcls, name_node->text, ambig,
                /*receiver_is_const=*/current_fn_
                    && current_fn_->is_const_method,
                argc, /*receiver_is_rvalue=*/false);
            if (m && !ambig) target = m;
            // An ambiguous set keeps the #543 re-pick (its #541
            // scorer); a class with no such member does not reach it.
            if (!m && !ambig) qualifier_class_found = true;
        }
    }
    // #926 — a callee qualified by a class-template SPECIALIZATION:
    // `tget<U, Tail...>::at(s.tail_)`, std/variant's by-type slot
    // walker calling the NEXT link in its own chain. Neither route
    // above reaches it — a `TemplateId` qualifier has no `text` for
    // the #639 base-walk, and a `resolved_decl` pinned on it names the
    // PRIMARY template, which never gets an ir::Function. So it fell
    // through to the bare-name fallback below, which looks `at` up
    // from `current_scope_` — the enclosing class's OWN scope — and
    // bound the call to ITSELF. The walker then never advanced past
    // its own link and ran off the end of the storage chain
    // ("FieldAccess index out of range"), which is what
    // `variant<int, string_view> p; p = sv;` traps on.
    //
    // Only the LOWERING-time instance takes this path: an instance
    // created during the semantic phase has its call sites pinned by
    // run_pipeline's resolve fixpoint, which is why the identical
    // program passes as soon as any `get<T>` elsewhere in the TU
    // forces the walker to be built early (#855's drain/resolve
    // fixpoint mints these instances but does not pin a call whose
    // qualifier only resolves through the registry).
    //
    // `class_for_qualifier`'s #581 branch chases a TemplateId
    // qualifier through the instance registry to the instantiated
    // class, which is exactly what is needed. The #639 note that it is
    // "not usable here" is about a BARE NameRef qualifier, where the
    // class name is shadowed in ordinary lookup by the destructor
    // Declaration; a TemplateId carries no such name and is unaffected.
    //
    // #2640 — once the qualifier is resolved to a class, THAT class is
    // where the member is looked up ([basic.lookup.qual]/1): a member it
    // does not have is not found, and the #543 enclosing-class re-pick
    // below must not run. It used to: `tget<U, Tail...>::at(n + 1)` with
    // an empty pack names `tget<double>`, a bodiless instance of the
    // only-declared primary, so `find_method` found nothing there and
    // #543 bound the call to the CALLER, `tget<double, int>::at` — a
    // self-call without bound. Such a call now stays unpinned and lowers
    // to the loud "call target unresolved" Placeholder. (No "implicit
    // instantiation of undefined template" diagnostic here: a bodiless
    // instance is not proof that no pattern matches while the
    // instantiator can file one off a forward-declared specialisation
    // that is defined later.)
    if (!target && callee.kind == NodeKind::QualifiedName
        && callee.children.size() >= 2 && name_node
        && name_node->kind == NodeKind::NameRef) {
        const Node* qual = callee.children[callee.children.size() - 2].get();
        const bool qual_is_specialization =
            qual
            && (qual->kind == NodeKind::TemplateId
                || (qual->kind == NodeKind::QualifiedName
                    && !qual->children.empty()
                    && qual->children.back()
                    && qual->children.back()->kind == NodeKind::TemplateId));
        if (qual_is_specialization) {
            if (Class* qcls = class_for_qualifier(*qual)) {
                qualifier_class_found = true;
                int argc = -1;
                if (n.children.size() >= 2 && n.children[1]
                    && n.children[1]->kind == NodeKind::ArgList) {
                    argc = static_cast<int>(n.children[1]->children.size());
                }
                bool ambig = false;
                // Wave d08 (#1452) — an unpinned `TB<T>::operator=(o)`
                // is the implicit assignment, as in the #639 branch.
                Function* m = name_node->text == "operator="
                    ? nullptr
                    : callable_select::find_method(
                          qcls, name_node->text, ambig,
                          /*receiver_is_const=*/false, argc,
                          /*receiver_is_rvalue=*/false);
                if (m && !ambig) target = m;
            }
        }
    }
    // Fallback for synth call sites that don't pre-populate
    // `resolved_decl` (e.g. `lower_coroutines` emitting
    // `__cpplet_coro_init(__frame)`): walk the scope
    // chain by name. Filter the candidate set by arity when
    // we know the call's argument count — a class with two
    // overloads (e.g. `compare(X)` + `compare(int, X)`)
    // would otherwise route every unqualified call to the
    // first overload in source order, regardless of how
    // many args the caller supplied. CB-35.
    //
    // CB-189(a) — skip this fallback when the callee is a
    // TemplateId. The bare-name lookup ignores the template
    // args and routes to whatever instance was registered first
    // under the bare head name; for `entry<__lambda_0_0>(p)`
    // inside a per-instance closure's host template, the
    // pre-synth `entry<__lambda_0>` Decl gets picked even
    // though the TemplateId arg names the right per-instance
    // closure. The TemplateId suffix-match below uses the args
    // and is the correct path here.
    //
    // #444 — also skip it when the semantic phase already bound the
    // callee name to a *non-function* entity: a local function-
    // pointer / callable-object variable shadowing an outer function
    // of the same name (`int f(); … int (*f)() = &h; f();`). The
    // bare-name lookup below re-resolves the name and, because the
    // variable's VarDecl has no entry in `fn_ast_to_ir_`, silently
    // walks past it to the shadowed outer function. The name is
    // already correctly bound — leave `target` null so the caller
    // takes the indirect-call / callable-object path instead.
    const bool callee_is_non_function_entity =
        resolved && resolved->kind == DeclKind::Variable;
    // #1238 — the rescue must honour the QUALIFICATION of the callee.
    // Until now the request below was always `{leaf}`, so a callee
    // written `c::spell(a, b)` whose leaf carries no `resolved_decl`
    // was looked up as the BARE name `spell` from `current_scope_`:
    // the call bound to whatever same-named function ORDINARY lookup
    // happened to reach, in any namespace, with only an arity filter
    // between it and a silent wrong target. cpplet's own
    // instantiate.cpp ran an anonymous-namespace `spell` that way for
    // months (#1235 — the pin it was standing in for is fixed, this is
    // the rescue itself). A by-leaf-name pick ACROSS SCOPES is never
    // allowed: for a QualifiedName callee we spell the whole path and
    // let `lookup` do the qualified walk, and when the qualifier is
    // not spellable as plain name components — a TemplateId
    // qualifier, whose route is the #926 branch above, or a leading
    // `::` with an empty first component — there is NO rescue at all.
    // An unpinned callee is then the loud
    // `Placeholder "call target unresolved: …"` that lower_call.cpp
    // already emits, per docs/design/consolidation/untyped.md: a
    // guess is worse than a stop.
    std::vector<std::string_view> rescue_path;
    bool rescue_path_ok = false;
    if (name_node && name_node->kind == NodeKind::NameRef) {
        if (callee.kind == NodeKind::QualifiedName) {
            rescue_path_ok = !callee.children.empty();
            for (const auto& c : callee.children) {
                if (!c || c->kind != NodeKind::NameRef || c->text.empty()) {
                    rescue_path_ok = false;
                    rescue_path.clear();
                    break;
                }
                rescue_path.push_back(c->text);
            }
        } else {
            rescue_path.push_back(name_node->text);
            rescue_path_ok = true;
        }
    }
    if (!target && current_scope_ && rescue_path_ok
        && callee.kind != NodeKind::TemplateId
        && !callee_is_non_function_entity) {
        LookupRequest req;
        req.path = rescue_path;
        req.from_scope = current_scope_;
        req.kind = LookupKind::Ordinary;
        // #1242 — `::f()` inside a member of a class that has an `f`:
        // this fallback re-looks-up the path #1238 spelled (the bare
        // leaf for a plain NameRef callee) from `current_scope_`,
        // which is the member's own class scope, and would hand back
        // the member. The leading `::` the parser
        // stripped is stamped on the node the qualifier introduced —
        // the callee itself for a `::ns::h()` QualifiedName, the leaf
        // when the callee IS the name.
        // `S(3)` of a class `S` in `template<class T> struct A : T`: a member `S`
        // of the dependent base is not visible ([temp.dep]/3).
        req.definition_context = callee.kind == NodeKind::NameRef && resolved
            && (resolved->kind == DeclKind::Type || resolved->kind == DeclKind::TypeAlias);
        apply_global_qualifier(st_, callee, req);
        apply_global_qualifier(st_, *name_node, req);
        LookupResult res = lookup_declared_before(st_, req, name_node->tu_order);   // #2612
        int call_arg_count = -1;
        if (n.children.size() >= 2 && n.children[1]
            && n.children[1]->kind == NodeKind::ArgList) {
            call_arg_count = static_cast<int>(
                n.children[1]->children.size());
        }
        // [P1] KEEP: any shape the window can't be read off —
        // no AST, non-FuncDef/FuncDecl (the guard keeps
        // arity_window's ctor arm unreachable here, matching the
        // pre-#471 filter), missing ParamList — passes.
        auto arity_ok = [call_arg_count](const Declaration* d) {
            if (call_arg_count < 0) return true;
            if (!d || !d->ast_node) return true;
            const Node& fa = *d->ast_node;
            if (fa.kind != NodeKind::FuncDef
                && fa.kind != NodeKind::FuncDecl) {
                return true;
            }
            const auto w = callable_select::arity_window(&fa);
            if (!w) return true;
            const auto argc = static_cast<std::size_t>(call_arg_count);
            return argc >= w->required && argc <= w->total;
        };
        // `viable` counts every candidate the arity filter admits that
        // also HAS an `ir::Function`; the pick is the FIRST of them in
        // source order unless the #1309 re-pick below overrules it, so
        // `viable > 1` still means the overload set reached this
        // rescue undecided by the resolver. The set is always walked
        // to completion (#1309 needs the whole candidate list; it used
        // to stop at the first hit unless the trace was on).
        std::size_t viable = 0;
        bool rescue_decided = false;
        std::vector<Function*> viable_fns;
        if (res.found_any() && !res.is_ambiguous) {
            // w118 r4 (#2136) — an instance of a function template one
            // of whose requests the instantiator REFUSED as having no
            // identity (`materialize_one reject no-identity` — e.g. a
            // `decltype` default nothing could answer) is not a rescue
            // target: the refused request's call is left unpinned and
            // reaches this by-name lookup, which cannot tell it from
            // any other unpinned call of the template, and binding it
            // to the instance ANOTHER call created ran `g<int, int>` on
            // an `N::S` silently. The loud `Placeholder "call target
            // unresolved"` stands instead. Templates with no refusal
            // keep the historical rescue.
            //
            // #2585 — the same holds for a call the RESOLVER pinned to
            // the function template's PRIMARY: it saw the call, ran
            // deduction against it, and selected no specialization
            // (a successful pick pins the instance itself). Every
            // specialization of that template this lookup finds was
            // made for SOME OTHER call — `cnt(a)` with an undeducible
            // `int a[sq(3)]` bound to the `cnt<7>` that `cnt(b)`
            // created, silently returning 7 for 9. Its arguments were
            // never deduced for this call, so it is no rescue target
            // either; the call stays the loud "call target unresolved".
            const InstanceRegistry* reg = st_.instance_registry();
            const Declaration* pinned_primary =
                (resolved && resolved->is_template) ? resolved : nullptr;
            const auto is_instance_of_found_template =
                [&res, reg, pinned_primary](const Declaration* d) {
                    if (pinned_primary && d && d->is_specialization
                        && d->specialization_of == pinned_primary) {
                        return true;
                    }
                    if (!reg || !d || !d->is_specialization
                        || !d->specialization_of
                        || !d->specialization_of->template_decl_node
                        || !reg->had_refused_no_identity(
                               d->specialization_of->template_decl_node)) {
                        return false;
                    }
                    for (const Declaration* o : res.candidates) {
                        if (o == d->specialization_of) return true;
                    }
                    return false;
                };
            for (const Declaration* d : res.candidates) {
                if (d && d->ast_node && arity_ok(d)
                    && !is_instance_of_found_template(d)) {
                    auto it = fn_ast_to_ir_.find(NodeKey{d->ast_node});
                    if (it != fn_ast_to_ir_.end()) {
                        ++viable;
                        viable_fns.push_back(it->second);
                        if (!target) target = it->second;
                    }
                }
            }
            // #1617 — REDECLARATIONS are one function, not an overload
            // set: a friend declared in a class template and defined at
            // namespace scope (`friend int peek(const W&);` + `int
            // peek(const W<int>&) {…}`) reaches here as two IR Functions
            // with the SAME parameter-type list, which the scorer below
            // can only call a tie. Collapse every candidate whose
            // receiver kind and parameter types (interned, so pointer
            // equality is type identity) equal an earlier one's; the
            // earlier keeps its source-order place, which is the pick
            // this rescue always made among redeclarations.
            std::vector<Function*> distinct_fns;
            for (Function* f : viable_fns) {
                bool dup = false;
                for (Function* g : distinct_fns) {
                    if (f == g) { dup = true; break; }
                    if (!f || !g || f->params.size() != g->params.size()
                        || f->owning_class != g->owning_class
                        || f->is_static != g->is_static) {
                        continue;
                    }
                    bool same = true;
                    for (std::size_t k = 0; k < f->params.size(); ++k) {
                        const Variable* pf = f->params[k].get();
                        const Variable* pg = g->params[k].get();
                        if (!pf || !pg || !pf->type || pf->type != pg->type) {
                            same = false;
                            break;
                        }
                    }
                    if (same) { dup = true; break; }
                }
                if (!dup) distinct_fns.push_back(f);
            }
            if (distinct_fns.size() == 1) rescue_decided = true;
            // #1309 — [over.ics.rank]/3.2.3 instead of source order.
            // An UNQUALIFIED call to an overloaded member from inside
            // another member of the same class (`insert(static_cast<
            // value_type&&>(kv))` in std/map's `multimap`) lands here
            // with `resolved_decl` unpinned, and the source-order pick
            // above chose `insert(const value_type&)` over
            // `insert(value_type&&)` for an XVALUE argument — a COPY
            // where the standard moves, which for a move-only mapped
            // type is not merely slow but ill-formed ("no callable
            // copy constructor"). The explicit-receiver path already
            // ranks such a tie (the #541 ambiguity-recovery re-pick);
            // ask the SAME scorer here. Narrow on purpose: only when
            // more than one candidate survived, only when the set is
            // uniform in whether it carries the implicit receiver (see
            // below), and only when the scorer returns a STRICT best —
            // a tie leaves the historical source-order pick untouched.
            //
            // #1420 — the set does NOT have to be methods. Source
            // order among FREE functions is how cpplet, compiling its
            // own src/, bound `instantiate_on_demand(*member, mapping,
            // pack_mapping, cls_decl, st, registry, diagnostics)`
            // (overload.cpp:7039, SEVEN arguments) to the FIVE-
            // parameter overload, whose two trailing `int depth = 1,
            // int max_depth = 1024` defaults make its arity window
            // [5, 7] admit a 7-argument call: `pack_mapping` (an
            // `unordered_map`) went into the `SymbolTable&` slot and
            // `registry` / `diagnostics` into the two `int`s, silently.
            // The resolver leaves the callee unpinned there because
            // `*member`'s type is unknown to the SEMANTIC phase
            // (`member` is a range-for `const auto&` whose `auto`
            // chains through `auto __it = __range.begin()`, and
            // `infer_type` cannot type that member call — a separate,
            // upstream gap), but by LOWERING time every argument has a
            // real IR type, so the same scorer that settles the member
            // case settles this one: the 7-parameter overload wins
            // 350 to 90 on exact structural matches.
            //
            // The uniformity gate is what `has_implicit_this` needs:
            // the scorer indexes ONE param array with ONE offset, so a
            // set mixing methods and free functions stays on the
            // historical source-order pick rather than scoring half of
            // it against the wrong slots.
            if (distinct_fns.size() > 1 && n.children.size() >= 2 && n.children[1]
                && n.children[1]->kind == NodeKind::ArgList) {
                // #1438 — the question is NOT "is this a member" but
                // "does `params[0]` hold the implicit receiver". A
                // STATIC member has `owning_class` set and NO `this`
                // ([class.static.mfct]/2; lower_collect.cpp:2129-2130
                // pushes the synthetic `this` only for
                // `owning && !mods.is_static`), so classifying it with
                // the non-static members scored every one of its
                // parameters ONE SLOT TO THE RIGHT — and the equal-
                // arity case is worse than a shifted score: the
                // `user_param_count < argc` guard below then drops
                // EVERY candidate and the rescue silently reverts to
                // the source-order pick #1309 exists to replace.
                bool all_with_this = true;
                bool all_without_this = true;
                for (Function* f : distinct_fns) {
                    const bool has_this =
                        f && f->owning_class && !f->is_static;
                    if (!f || !has_this || f->params.empty()) {
                        all_with_this = false;
                    }
                    if (!f || has_this) all_without_this = false;
                }
                // A set MIXING the two (a static and a non-static
                // overload of one name) keeps the historical source-
                // order pick, exactly as #1420 left a mixed free /
                // member set: one param array, one offset.
                if (all_with_this || all_without_this) {
                    const Node& args_ast = *n.children[1];
                    std::vector<TypePtr> arg_types;
                    std::vector<std::vector<TypePtr>> list_elem_types;
                    SemanticBindingVeto veto;
                    prelower_repick_args(args_ast, arg_types, list_elem_types,
                                         &veto);
                    // #2017 — a braced argument whose elements have no
                    // IR type yet (a body-block local, the #1089 note)
                    // cannot be asked [over.ics.list]/5's per-element
                    // question, so a pick here would be the #1617
                    // guess: leave the call to the lowering, which
                    // re-picks with typed elements.
                    bool untyped_list_elem = false;
                    for (std::size_t k = 0; k < args_ast.children.size();
                         ++k) {
                        const Node* a = args_ast.children[k].get();
                        if (!a || a->kind != NodeKind::InitList) continue;
                        for (std::size_t j = 0; j < a->children.size(); ++j) {
                            const Node* e = a->children[j].get();
                            if (e && e->kind != NodeKind::InitList
                                && !list_elem_types[k][j]) {
                                untyped_list_elem = true;
                            }
                        }
                    }
                    if (binding_pass_ && untyped_list_elem) {
                        // unmemoised: `rescue_decided` stays false
                    } else if (Function* best =
                            callable_select::repick_method_by_score(
                                module_->target.info,
                                distinct_fns, args_ast, arg_types,
                                /*has_implicit_this=*/all_with_this,
                                &list_elem_types, &veto)) {
                        target = best;
                        rescue_decided = true;
                    }
                }
            }
            // #1617 — an overload set the scorer could NOT settle
            // (a tie, or an argument with no IR type yet) is never
            // bound to its FIRST declaration: that is a guess, and a
            // guess is silent — `pick(m)` with `m` a `decltype(...)`-
            // typed local took `pick(int)` over `pick(long)`. During
            // the binding pre-pass (`binding_pass_`, run at FUNCTION
            // scope, where a body-block local has no type yet — the
            // #1089 note on `bind_callsites_in_body`) the call is left
            // unmemoised so the lowering asks again with typed
            // arguments; at lowering time the call stays unresolved and
            // lower_call.cpp's loud `Placeholder "call target
            // unresolved"` stands instead of the first overload.
            if (viable > 1 && !rescue_decided) target = nullptr;
            // #1241 — the census. `firings` counts every pick this
            // rescue makes, `multi_viable` the picks that had MORE
            // THAN ONE viable candidate, i.e. the ones the resolver
            // left for arity + source order (or, since #1309, for the
            // re-pick above) to settle — exactly the set a
            // `viable > 1 => DECLINE` arm would refuse, which is why
            // there is no separate "declined" number.
            if (target) {
                ++g_rescue_census.firings;
                if (viable > 1) ++g_rescue_census.multi_viable;
            }
        }
        // The rescue is LOUD: every firing names the callee as WRITTEN,
        // the function the scope walk bound it to and the candidate
        // count, so a wave can histogram what the semantic resolver
        // still leaves unpinned. Every firing is a resolver gap; a
        // firing with `viable > 1` picked by arity alone and is the
        // remaining shape that can still land on the wrong overload.
        if (kDbgCalleeRescue) {
            std::string spelling;
            for (std::size_t k = 0; k < rescue_path.size(); ++k) {
                if (k) spelling += "::";
                spelling.append(rescue_path[k].data(),
                                rescue_path[k].size());
            }
            const std::string picked =
                target ? std::string(target->name) : std::string("NONE");
            std::fprintf(stderr,
                "[callee-rescue] %.*s spelled=%s candidates=%zu viable=%zu "
                "picked=%s argc=%d at %u:%u%s\n",
                (int)name_node->text.size(), name_node->text.data(),
                spelling.c_str(), res.candidates.size(), viable,
                picked.c_str(), call_arg_count,
                callee.start_loc.line, callee.start_loc.column,
                callee.kind == NodeKind::QualifiedName ? " QUALIFIED" : "");
        }
    } else if (kDbgCalleeRescue && !target && current_scope_ && name_node
               && name_node->kind == NodeKind::NameRef
               && callee.kind != NodeKind::TemplateId
               && !callee_is_non_function_entity
               && !rescue_path_ok) {
        // #1238 — a callee whose qualifier this pass cannot spell gets
        // NO by-name rescue; say so instead of silently guessing.
        std::fprintf(stderr,
            "[callee-rescue] %.*s DECLINED unspellable-qualifier at %u:%u\n",
            (int)name_node->text.size(), name_node->text.data(),
            callee.start_loc.line, callee.start_loc.column);
    }
    // CB-184 — explicit-template-args call `my_cast<int>(p)` /
    // `std::any_cast<T>(p)`. The TemplateId itself doesn't carry
    // resolved_decl; the head's resolved_decl points at the primary
    // template (which never gets an IR Function — only instances do),
    // so the maps above all miss. Rebuild the mangled spelling
    // `<head><arg, …>` via `canonical::spell` and suffix-match a
    // Function in `module_->functions` — same shape as the FuncAddr
    // CB-181 fix in lower_expr.cpp, here for the direct-call path.
    if (!target && callee.kind == NodeKind::TemplateId
        && callee.children.size() >= 2
        && callee.children[0] && callee.children[1]
        && callee.children[1]->kind == NodeKind::TemplateArgList) {
        const Node& head = *callee.children[0];
        std::string_view head_text;
        if (head.kind == NodeKind::NameRef) head_text = head.text;
        else if (head.kind == NodeKind::QualifiedName
                  && !head.children.empty()
                  && head.children.back())
            head_text = head.children.back()->text;
        if (!head_text.empty()) {
            std::string mangled;
            mangled.append(head_text.data(), head_text.size());
            mangled.push_back('<');
            const Node& args = *callee.children[1];
            bool ok = true;
            for (std::size_t k = 0; k < args.children.size(); ++k) {
                if (k) mangled.append(", ");
                if (!args.children[k]
                    || !canonical::spell(*args.children[k], mangled, module_->target.info)) {
                    ok = false; break;
                }
            }
            if (ok) {
                mangled.push_back('>');
                std::vector<Function*> matches;
                for (const auto& fp : module_->functions) {
                    Function* f = fp.get();
                    if (!f) continue;
                    // Skip class members: ctors/dtors/methods share
                    // name suffixes with free function templates
                    // (e.g. `X<int>::X<int>` has name "X<int>" and
                    // would shadow the free `operator+<X<int>>`
                    // call's intent). Only free function templates
                    // should resolve via this fallback.
                    if (f->owning_class) continue;
                    if (f->is_constructor || f->is_destructor) continue;
                    std::string_view fname = f->name;
                    if (fname.size() < mangled.size()) continue;
                    if (fname.substr(fname.size() - mangled.size())
                        != mangled) continue;
                    // Require the suffix to start at a name-segment
                    // boundary — either the full name (no prefix) or
                    // preceded by `::`. Otherwise `reverse_iterator<int*>`
                    // would silently match `make_reverse_iterator<int*>`
                    // (the templated free fn whose body returns
                    // `reverse_iterator<Iterator>(i)`), and the call site
                    // would re-bind to itself → infinite recursion at
                    // runtime.
                    const std::size_t prefix_len = fname.size()
                        - mangled.size();
                    if (prefix_len > 0) {
                        if (prefix_len < 2) continue;
                        if (fname.substr(prefix_len - 2, 2) != "::")
                            continue;
                    }
                    matches.push_back(f);
                }
                if (matches.size() == 1) {
                    target = matches.front();
                } else if (matches.size() > 1) {
                    // CB-200 transitive — `any_cast<int>` has overloaded
                    // templates that all instantiate under the SAME
                    // canonical name. Disambiguate by walking the call
                    // args and matching each to candidate param types
                    // (peeling Reference/Pointer/cv layers via simple
                    // structural compare). Pick the unique candidate
                    // whose param signature aligns with the call shape.
                    auto same_struct = [](TypePtr a, TypePtr b) {
                        if (!a || !b) return false;
                        if (a->kind != TypeKind::Struct
                            || b->kind != TypeKind::Struct) return false;
                        return a->class_def == b->class_def;
                    };
                    auto peel = [](TypePtr t) {
                        while (t && (t->kind == TypeKind::Reference)) {
                            t = t->pointee;
                        }
                        return t;
                    };
                    Function* best = nullptr;
                    int best_score = -1;
                    bool tie = false;
                    auto sig_same = [](Function* a, Function* b) {
                        if (!a || !b) return false;
                        if (a->params.size() != b->params.size()) return false;
                        for (std::size_t k = 0; k < a->params.size(); ++k) {
                            TypePtr ta = a->params[k] ? a->params[k]->type : nullptr;
                            TypePtr tb = b->params[k] ? b->params[k]->type : nullptr;
                            if (ta != tb) return false;
                        }
                        return a->return_type == b->return_type;
                    };
                    if (n.children.size() >= 2 && n.children[1]
                        && n.children[1]->kind == NodeKind::ArgList) {
                        const Node& args_n = *n.children[1];
                        for (Function* f : matches) {
                            // Arity check.
                            if (f->params.size() != args_n.children.size()) continue;
                            int score = 0;
                            bool ok = true;
                            for (std::size_t k = 0; k < args_n.children.size(); ++k) {
                                if (!args_n.children[k]) { ok = false; break; }
                                IrNodePtr arg_ir =
                                    lower_expr(*args_n.children[k]);
                                if (!arg_ir) { ok = false; break; }
                                TypePtr arg_t = arg_ir->type;
                                TypePtr param_t = f->params[k]
                                    ? f->params[k]->type : nullptr;
                                if (!arg_t || !param_t) { ok = false; break; }
                                // Exact kind match scores best; pointer-
                                // to-pointer with same struct pointee
                                // scores next.
                                if (arg_t->kind == param_t->kind) {
                                    if (arg_t->kind == TypeKind::Pointer) {
                                        if (same_struct(peel(arg_t->pointee),
                                                         peel(param_t->pointee))) {
                                            score += 10;
                                        } else if (arg_t->pointee && param_t->pointee
                                                   && arg_t->pointee->kind == param_t->pointee->kind) {
                                            score += 5;
                                        }
                                    } else {
                                        score += 10;
                                    }
                                } else {
                                    ok = false; break;
                                }
                            }
                            if (!ok) continue;
                            if (score > best_score) {
                                best = f; best_score = score; tie = false;
                            } else if (score == best_score) {
                                if (!sig_same(best, f)) tie = true;
                            }
                        }
                    }
                    if (best && !tie) target = best;
                }
            }
        }
    }
    // #543 — a member inherited from a CLASS-TEMPLATE base, called
    // unqualified from a derived member body (`struct M :
    // std::vector<int> { void go() { push_back(1); } }`). Unqualified
    // lookup pins the PRIMARY template's FuncDef — that is where the
    // member is declared — while `fn_ast_to_ir_` is keyed on the
    // INSTANTIATED member's AST, so every map above misses and the
    // call lowered to a "call target unresolved" Placeholder. The
    // enclosing class's flattened method list already carries the
    // instantiated member; re-pick there by name. Gated on the pin
    // naming a Function — or nothing at all, which is what an
    // overload set in a template base leaves behind — so a
    // function-pointer variable or a callable-object receiver
    // (both bound to a `DeclKind::Variable`, #444) never reaches
    // this path.
    if (!target && current_class_ && name_node
        && name_node->kind == NodeKind::NameRef
        && callee.kind != NodeKind::TemplateId
        && !qualifier_class_found
        && (!resolved || resolved->kind == DeclKind::Function)) {
        int call_arg_count = -1;
        if (n.children.size() >= 2 && n.children[1]
            && n.children[1]->kind == NodeKind::ArgList) {
            call_arg_count = static_cast<int>(
                n.children[1]->children.size());
        }
        bool ambig = false;
        Function* m = find_method(current_class_, name_node->text, ambig,
                                  /*receiver_is_const=*/false,
                                  call_arg_count);
        if (m && !ambig) {
            target = m;
        } else if (ambig && n.children.size() >= 2 && n.children[1]
                   && n.children[1]->kind == NodeKind::ArgList) {
            // A base-declared overload set ties in find_method exactly
            // as it does for an explicit receiver — run the same
            // ambiguity-recovery re-pick `lower_member_call` uses
            // (#541) rather than giving up. `push_back(const T&)` /
            // `push_back(T&&)` is the shape that makes this the norm,
            // not the exception, for a std-container base.
            const Node& args_ast = *n.children[1];
            std::vector<Function*> hits =
                callable_select::repick_candidates(current_class_,
                                                   name_node->text);
            std::vector<TypePtr> arg_types;
            std::vector<std::vector<TypePtr>> list_elem_types;
            SemanticBindingVeto veto;
            prelower_repick_args(args_ast, arg_types, list_elem_types,
                                 &veto);
            target = callable_select::repick_method_by_score(
                module_->target.info,
                hits, args_ast, arg_types, /*has_implicit_this=*/true,
                &list_elem_types, &veto);
        }
    }
    return prefer_definition_over_declaration(target);
}

// A function forward-declaration (`T f(A);`) and its definition
// (`T f(A) { … }`) collect into two distinct IR Functions sharing the
// same name + signature — the declaration's `body` is null. The same
// shape arises for a friend-template declaration inside a class paired
// with an out-of-line free-fn definition. When a call binds to the
// body-less declaration (it's first in source order, so the
// resolved_decl / name-fallback paths can land on it), redirect to the
// definition. Matches by name + arity + param-type identity + the same
// owning_class / ctor / dtor role so overloads stay distinct. CB-167.
//
// #763 — "is a definition" must be read off the AST, not off `body`.
// This helper runs from `bind_callsites_in_body`, which is called at
// the START of each per-function lowering iteration: at that point
// `lower_bodies` has attached a body to nothing but the functions it
// already walked, so a definition that comes LATER in the module still
// has `body == nullptr` and the old `!f->body` guard skipped it. The
// call then stayed pinned to the forward declaration and the run died
// with "function 'f' has no body". The AST kind is known from collect
// time onward, so it answers the question at every point in the
// pipeline.
Function* Lowerer::prefer_definition_over_declaration(Function* target) {
    if (!target || callable_select::is_definition(*target)) return target;
    for (Function* f : module_->functions_named(target->owning_class, target->name)) {
        if (f == target || !callable_select::is_definition(*f)) continue;
        if (callable_select::same_signature(*f, *target)) return f;
    }
    return target;
}

// Two-pass refactor (slice 3 — overloadable UnaryOp).
// Compute the overload-resolved class operator target for a
// UnaryOp / PostfixUnaryOp node. Returns nullptr when the
// operator doesn't resolve to a user-defined member — caller
// falls back to primitive emission.
//
// Cleaner shape than `resolve_binary_op_target`: no speculative
// LHS lowering, just `infer_type` + `lower_type` + `find_method`
// on both the unresolved-decl and resolved-decl-but-not-in-map
// paths.
Function* Lowerer::resolve_unary_op_target(const Node& n) {
    if (n.children.empty()) return nullptr;
    // #2714 — `__builtin_addressof(x)`'s fold never calls `operator&`.
    if (n.is_builtin_addressof) return nullptr;
    Function* target = nullptr;
    // Unresolved-decl fallback (CB-71): when `resolve_operator`
    // didn't pin `n.resolved_decl` — typical when the operand
    // is a using-alias to a class-template instance (e.g.
    // `chrono::seconds`, an alias for `duration<int64_t>`) and
    // `try_member_operator`'s class-path lookup landed on the
    // alias Decl instead of the underlying class — try a
    // direct member-operator lookup on the operand's instance
    // IR Class via `find_method`. Restricted to the unary
    // overloadable operators (`++ -- * + - ~ !`) so primitive
    // built-in unary ops on int/bool/etc. don't pay for an
    // unnecessary class probe.
    if (!n.resolved_decl) {
        std::string_view op_name;
        switch (n.punct_id) {
            case PunctuatorId::PlusPlus:   op_name = "operator++"; break;
            case PunctuatorId::MinusMinus: op_name = "operator--"; break;
            case PunctuatorId::Star:       op_name = "operator*"; break;
            case PunctuatorId::Plus:       op_name = "operator+"; break;
            case PunctuatorId::Minus:      op_name = "operator-"; break;
            case PunctuatorId::Tilde:      op_name = "operator~"; break;
            case PunctuatorId::LogicalNot: op_name = "operator!"; break;
            default: break;
        }
        if (!op_name.empty()) {
            NodePtr recv_t = infer_type(*n.children[0], st_,
                                          current_scope_);
            if (recv_t) {
                const Node* probe = recv_t.get();
                while (probe
                       && (probe->kind == NodeKind::ReferenceType
                            || probe->kind == NodeKind::QualifiedType)) {
                    if (probe->children.empty()
                        || !probe->children[0]) {
                        probe = nullptr;
                        break;
                    }
                    probe = probe->children[0].get();
                }
                if (probe) {
                    TypePtr recv_irt = lower_type(*probe);
                    Class* recv_cls = (recv_irt
                        && recv_irt->kind == TypeKind::Struct)
                            ? recv_irt->class_def : nullptr;
                    if (recv_cls) {
                        bool ambig = false;
                        target = find_method(recv_cls, op_name, ambig,
                                              operand_receiver_is_const(n),
                                              /*call_arg_count=*/0,
                                              ast_receiver_is_rvalue(*n.children[0]));
                    }
                }
            }
        }
    }
    // PostfixUnaryOp (`a++` / `a--`) routes to the 1-arg overload
    // `operator++(int)` / `operator--(int)`. The dummy `int` is
    // what disambiguates pre from post — the call site emits only
    // `this`, but the method lookup must match arity-1. The
    // resolver pins `resolved_decl` at one of the two same-named
    // operators (declaration-order-first, usually the pre form);
    // re-pick by arity here for postfix on a class operand.
    if (n.kind == NodeKind::PostfixUnaryOp
        && (n.punct_id == PunctuatorId::PlusPlus
             || n.punct_id == PunctuatorId::MinusMinus)
        && !n.children.empty()) {
        std::string_view op_name =
            (n.punct_id == PunctuatorId::PlusPlus) ? "operator++" : "operator--";
        NodePtr recv_t = infer_type(*n.children[0], st_,
                                      current_scope_);
        const Node* probe = recv_t.get();
        while (probe
               && (probe->kind == NodeKind::ReferenceType
                    || probe->kind == NodeKind::QualifiedType)) {
            if (probe->children.empty() || !probe->children[0]) {
                probe = nullptr; break;
            }
            probe = probe->children[0].get();
        }
        if (probe) {
            TypePtr recv_irt = lower_type(*probe);
            Class* recv_cls = (recv_irt
                && recv_irt->kind == TypeKind::Struct)
                    ? recv_irt->class_def : nullptr;
            if (recv_cls) {
                bool ambig = false;
                Function* post = find_method(recv_cls, op_name, ambig,
                                              operand_receiver_is_const(n),
                                              /*call_arg_count=*/1,
                                              ast_receiver_is_rvalue(*n.children[0]));
                if (post) target = post;
            }
        }
    }
    if (!target && n.resolved_decl && n.resolved_decl->ast_node) {
        auto it = fn_ast_to_ir_.find(NodeKey{n.resolved_decl->ast_node});
        if (it != fn_ast_to_ir_.end()) {
            target = it->second;
        } else if (n.resolved_decl->owning_scope
                   && n.resolved_decl->owning_scope->kind
                        == ScopeKind::Class) {
            // Picker pinned the primary template's member
            // operator (e.g. `back_insert_iterator<C>::operator*`);
            // the lowerer holds the instance's method under a
            // different ast_node. Mirror lower_binary_op's CB-40
            // recovery for the unary case — look up the method
            // on the operand's instance class via `find_method`.
            NodePtr recv_t = infer_type(*n.children[0], st_,
                                          current_scope_);
            if (recv_t) {
                const Node* probe = recv_t.get();
                while (probe
                       && (probe->kind == NodeKind::ReferenceType
                            || probe->kind == NodeKind::QualifiedType)) {
                    if (probe->children.empty() || !probe->children[0]) {
                        probe = nullptr;
                        break;
                    }
                    probe = probe->children[0].get();
                }
                if (probe) {
                    TypePtr recv_irt = lower_type(*probe);
                    Class* recv_cls = (recv_irt
                        && recv_irt->kind == TypeKind::Struct)
                            ? recv_irt->class_def : nullptr;
                    if (recv_cls) {
                        std::string_view m_name =
                            n.resolved_decl->name;
                        bool ambig = false;
                        // Unary member operator: arity is 0
                        // (PostfixUnaryOp's dummy `int` param is
                        // synthetic — the IR call passes just
                        // `this`).
                        // #2260: retain the selected primary overload
                        // when mapping it into the receiver instance.
                        target = resolve_member_call_target_pinned(n, recv_cls);
                        if (!target) {
                            target = find_method(recv_cls, m_name, ambig,
                                                  operand_receiver_is_const(n),
                                                  /*call_arg_count=*/0,
                                                  ast_receiver_is_rvalue(*n.children[0]));
                        }
                    }
                }
            }
        }
    }
    // #1239 — the implicit object argument's cv-qualification is part
    // of the pick. Arity is 0 for the prefix/plain unary operators and
    // 1 for the postfix `a++` / `a--` form (its synthetic `int`).
    const bool postfix_form =
        n.kind == NodeKind::PostfixUnaryOp
        && (n.punct_id == PunctuatorId::PlusPlus
             || n.punct_id == PunctuatorId::MinusMinus);
    // #1447 — the CB-167 declaration/definition reunion, as in
    // `resolve_binary_op_target`: a unary `ns::operator-` declared in
    // the namespace and defined out of line is two `ir::Function`s.
    return prefer_definition_over_declaration(
        narrow_op_target_to_const_receiver(target, n,
                                           postfix_form ? 1 : 0));
}

// Two-pass refactor (slice 5 — member-call pinned target).
// Resolve the method for `obj.method(args)` / `obj->method(args)`
// when the semantic phase pinned `method_ast.resolved_decl` and
// the corresponding IR Function is already in `fn_ast_to_ir_`.
// The find_method-on-receiver-class fallback that runs for
// class-template instances (where the resolver pinned the
// primary's overload but the IR holds the substituted method
// under a different ast_node) stays inline in
// `lower_call_expr` — it needs the receiver class which is
// only known after lowering the receiver expression.
Function* Lowerer::resolve_member_call_target_pinned(const Node& method_ast,
                                                      Class* receiver) {
    if (!method_ast.resolved_decl
        || !method_ast.resolved_decl->ast_node) {
        return nullptr;
    }
    auto it = fn_ast_to_ir_.find(NodeKey{method_ast.resolved_decl->ast_node});
    if (it != fn_ast_to_ir_.end()) return it->second;
    return receiver ? method_cloned_from(receiver, method_ast.resolved_decl->name,
                                         *method_ast.resolved_decl->ast_node)
                    : nullptr;
}

// Two-pass refactor (slice 4 — SubscriptExpr).
// Resolve the class `operator[]` target for a subscript node
// whose receiver class is known at resolve-time. Only handles
// the `resolved_decl`-pinned shape (where the semantic
// overload resolver landed on the operator and the IR Function
// is already in `fn_ast_to_ir_`). The class-template-receiver
// fallback that has to lower the base expression to read its
// IR type stays inline in `lower_subscript_expr` — it needs
// lowering-time state that the binding pass doesn't carry.
Function* Lowerer::resolve_subscript_target(const Node& n) {
    if (!n.resolved_decl || !n.resolved_decl->ast_node) return nullptr;
    const Node& fn_ast = *n.resolved_decl->ast_node;
    if (fn_ast.kind != NodeKind::FuncDef
        && fn_ast.kind != NodeKind::FuncDecl) return nullptr;
    if (!n.resolved_decl->owning_scope
        || n.resolved_decl->owning_scope->kind != ScopeKind::Class) {
        return nullptr;
    }
    auto it = fn_ast_to_ir_.find(NodeKey{&fn_ast});
    if (it == fn_ast_to_ir_.end()) return nullptr;
    // #1239 — `a[i]` takes `a` as the implicit object argument; the
    // explicit arity is the index count (one per child after the base,
    // C++23 multi-index included).
    // #1447 — plus the CB-167 reunion, as in the other two binders.
    return prefer_definition_over_declaration(
        narrow_op_target_to_const_receiver(
            it->second, n, static_cast<int>(n.children.size()) - 1));
}

}  // namespace detail
}  // namespace ir
