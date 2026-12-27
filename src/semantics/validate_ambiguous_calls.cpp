#include "semantics/validate_ambiguous_calls.h"

#include "diagnostics/diagnostics.h"
#include "lexer/token.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/builtin_kinds.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/object_class.h"
#include "semantics/overload.h"
#include "semantics/scope.h"
#include "semantics/scope_predicates.h"
#include "semantics/symbol_table.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

using ast_helpers::is_synthesised_name;   // #1052 D1 — one definition

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

// The fundamental arithmetic types this pass is willing to rank: every
// integer KIND (T2, #2300 — the ONE mapping, `semantics::int_kind_of`),
// `float` and `double`. Each value is a distinct C++ type, so "same
// value" *is* "same type" — which keeps `long` and `long long` (identical
// widths on LP64) from collapsing into one. `long double` and the
// extended floating types are deliberately absent: this pass ranks only
// the conversions it mirrors exactly.
struct Arith {
    enum class Cat : std::uint8_t { Integer, Float, Double };
    Cat cat = Cat::Integer;
    target::IntKind ik = target::IntKind::Int;

    static Arith integer(target::IntKind k) { return Arith{Cat::Integer, k}; }
    static Arith floating() { return Arith{Cat::Float, target::IntKind::Int}; }
    static Arith dbl() { return Arith{Cat::Double, target::IntKind::Int}; }
    bool operator==(const Arith& o) const {
        return cat == o.cat && (cat != Cat::Integer || ik == o.ik);
    }
    bool operator!=(const Arith& o) const { return !(*this == o); }
    // A stable small integer per type (for `arith_signature`'s return).
    int id() const {
        return cat == Cat::Integer ? static_cast<int>(ik)
                                   : static_cast<int>(target::kIntKindCount)
                                         + static_cast<int>(cat);
    }
};

bool is_floating(Arith a) { return a.cat != Arith::Cat::Integer; }


// `arg -> param` is an integral promotion ([conv.prom]): `param` is the
// ONE promotion rule's answer for `arg` — the same predicate
// `overload_conversions.cpp`'s `is_integral_promotion` asks.
bool integral_promotion(Arith src, Arith dst, const target::TargetInfo& ti) {
    if (is_floating(src) || is_floating(dst) || src == dst) return false;
    return semantics::promoted_int_kind(src.ik, ti)
        == dst.ik;
}

// Conversion-sequence rank, mirroring `overload_conversions.cpp`'s ladder (exact 0,
// promotion 20, conversion 30 plus a sub-band). The absolute values do not
// matter — only the ordering, and that it matches what the picker uses, so
// this pass never calls a set ambiguous that the picker orders (or the
// other way round).
constexpr int kExact          = 0;
constexpr int kPromotion      = 20;
constexpr int kConversion     = 30;
// Arithmetic conversions have NO signedness, numeric-family or boolean
// sub-band ([over.ics.rank]: `int -> long`, `int -> unsigned`, `long ->
// unsigned char`, `int -> double` and `int -> bool` are one rank — the
// one boolean-conversion tie-break, [over.ics.rank]/4.1, is a POINTER or
// pointer-to-member -> `bool`, and no pointer is ranked here), as the
// picker's ladder says (overload_internal.h kRankConversion; its
// kSubConvBoolean applies to a pointer argument only). This pass once
// ranked a sign change and a cross-family conversion below a same-sign
// one, so `three(long)` against `three(int)` / `three(unsigned char)` /
// `three(double)` read as pinned to `three(int)`, never diagnosed, while
// the picker left it unresolved (#2573, exposed by aarch64's unsigned
// `char`); and it ranked an arithmetic -> `bool` conversion below the
// others, so `f(unsigned)` against `f(int)` / `f(bool)` was never
// diagnosed (g++ / clang: ambiguous), and `f(double)` there trapped at
// run time with the call unresolved (#2573 review).
int ics_rank(Arith src, Arith dst, const target::TargetInfo& ti) {
    if (src == dst) return kExact;
    if (integral_promotion(src, dst, ti)) return kPromotion;
    if (src == Arith::floating() && dst == Arith::dbl()) return kPromotion;
    return kConversion;
}

// A `BuiltinType` node reduced to an `Arith`, or "not one of ours":
// through the ONE mapping for the integer kinds; `float` and `double`
// (no modifier) for the floating ones.
bool classify_arith(const Node* t, Arith& out) {
    if (!t || t->kind != NodeKind::BuiltinType) return false;
    if (const std::optional<target::IntKind> k = semantics::int_kind_of(*t)) {
        out = Arith::integer(*k);
        return true;
    }
    if (t->type_modifiers != 0) return false;   // `long double` is out of scope
    if (t->keyword_id == KeywordId::Float) {
        out = Arith::floating();
        return true;
    }
    if (t->keyword_id == KeywordId::Double) {
        out = Arith::dbl();
        return true;
    }
    return false;
}

using ast_helpers::peel_parens;   // #1052 D1 — one definition

// Top-level cv-qualification on a by-value parameter is not part of the
// function's signature ([dcl.fct]/5), so `const int` ranks as `int`.
// #1052 D2 — one `peel_cv`; the inline copy that stood here differed
// only in handing back a CHILDLESS `QualifiedType` unchanged where the
// shared one returns null, and both call sites feed the result straight
// to `classify_arith`, which answers false for null and for every kind
// that is not `BuiltinType` alike.
using ast_helpers::peel_cv;

// A class head that names a base: `using Base::f;` can then merge base
// members into the derived overload set, and a base declaration of the
// name can be hidden rather than overloaded. Neither is modelled here.
bool has_base(const Declaration& cls) {
    const Node* n = cls.ast_node;
    if (!n) return true;
    for (const auto& c : n->children) {
        if (c && (c->kind == NodeKind::BaseSpec
                  || c->kind == NodeKind::BaseSpecList)) {
            return true;
        }
    }
    return false;
}

bool bases_readable(const Declaration* cls, std::string_view name,
                    const SymbolTable& st, int depth = 0);

// The class body of a class-template pattern (a primary or a partial
// specialisation sits under its TemplateParams scope; an explicit
// specialisation's introduced scope is the class itself).
const Scope* pattern_body(const Declaration* d) {
    if (!d || !d->introduced_scope) return nullptr;
    if (const Scope* b =
            scope_pred::class_body_of_template_params(d->introduced_scope)) {
        return b;
    }
    return d->introduced_scope->kind == ScopeKind::Class ? d->introduced_scope
                                                         : nullptr;
}

// No instance of the class template `primary` can supply `name`: neither
// its primary nor any of its partial / explicit specialisations declares
// it, and every base each of them names is itself readable for `name`
// (review8 r3 l1-l3: a primary with a plain base, a non-matching
// specialisation). A specialisation whose head is qualified is not
// recorded against the primary, so its existence alone declines.
bool template_cannot_supply(const Declaration* primary, std::string_view name,
                            const SymbolTable& st, int depth) {
    if (!st.qualified_specializations_named(primary->name).empty()) {
        return false;
    }
    auto pattern_ok = [&](const Declaration* d) {
        const Scope* body = pattern_body(d);
        return body && !body->find_direct(name)
               && bases_readable(d, name, st, depth + 1);
    };
    if (!pattern_ok(primary)) return false;
    for (const Declaration* sp : st.specializations_of(primary)) {
        if (!pattern_ok(sp)) return false;
    }
    return true;
}

// Every base of `cls`, transitively, is one ordinary lookup reads for
// `name` before instantiation: a resolved, non-template class with its own
// scope; or a class TEMPLATE (a template-id base is recorded as its
// primary, which has no instance scope until `instantiate_all`) that
// provably cannot supply `name` in any instance (`template_cannot_supply`;
// review8 r2 k4: `struct D : B<int>` with an empty `B` keeps the diagnosis
// of `f(x)`). A class head naming a base
// scope_builder left unresolved (an empty `bases`) is not readable.
bool bases_readable(const Declaration* cls, std::string_view name,
                    const SymbolTable& st, int depth) {
    if (!cls || depth > 64) return false;
    if (cls->bases.empty()) return !has_base(*cls);
    for (const Declaration* b : cls->bases) {
        if (!b || b->is_specialization || b->is_dependent
            || !b->introduced_scope) {
            return false;
        }
        if (b->is_template) {
            if (!template_cannot_supply(b, name, st, depth)) return false;
            continue;
        }
        if (!bases_readable(b, name, st, depth + 1)) return false;
    }
    return true;
}

// #2300 T6 S6 review8 r2 — the class a hoisted closure was written in when
// it was written OUTSIDE every block (a default member initializer, a
// mem-initializer, a default argument), keyed by the closure's name
// (`lower_lambdas` tags the LambdaExpr with it). Such a closure has no
// `lambda_enclosing` (that edge records a block), yet its body's names are
// looked up in that class ([expr.prim.lambda.closure]/… — the lambda's
// enclosing scope).
using ClosureHomes = std::unordered_map<std::string_view, Scope*>;

void collect_closure_homes(const Node& n, Scope* cls, bool in_block,
                           const SymbolTable& st, ClosureHomes& out) {
    if (n.kind == NodeKind::LambdaExpr && !n.text.empty() && cls && !in_block) {
        out.emplace(n.text, cls);
    }
    Scope* next_cls = cls;
    bool next_in_block = in_block;
    if (n.kind == NodeKind::ClassDecl) {
        const Scope* sc = st.scope_for(&n);
        next_cls = (sc && sc->kind == ScopeKind::Class)
                       ? const_cast<Scope*>(sc) : nullptr;
        next_in_block = false;
    } else if (n.kind == NodeKind::FuncDef || n.kind == NodeKind::CtorDef) {
        // An out-of-class member definition (`int D::m(int a = [] { … }())`,
        // r3 c5) sits at namespace scope; its function scope's chain reaches
        // the class it belongs to.
        for (const Scope* fs = st.scope_for(&n); fs; fs = fs->parent) {
            if (fs->kind == ScopeKind::Class) {
                next_cls = const_cast<Scope*>(fs);
                break;
            }
        }
    } else if (n.kind == NodeKind::Block) {
        next_in_block = true;
    }
    for (const auto& c : n.children) {
        if (!c) continue;
        // A lambda's own body is not a block of the enclosing function: a
        // lambda nested in a default-member-initializer / default-argument
        // lambda is still homed in the class (r3 c17).
        if (n.kind == NodeKind::LambdaExpr && c->kind == NodeKind::Block) {
            for (const auto& g : c->children) {
                if (g) collect_closure_homes(*g, next_cls, next_in_block, st, out);
            }
            continue;
        }
        collect_closure_homes(*c, next_cls, next_in_block, st, out);
    }
}

// The type of an argument expression, when the pass can name it exactly.
// Literals carry their suffix in `type_modifiers` / `keyword_id`; a plain
// identifier must resolve to exactly one variable or parameter whose
// declared type is one of the accepted fundamental types.
bool arg_type(const Node* e, Scope* from, const SymbolTable& st,
              const ClosureHomes& homes, Arith& out) {
    e = peel_parens(e);
    if (!e) return false;
    switch (e->kind) {
        case NodeKind::IntegerLit: {
            // [lex.icon]/3 — the ONE literal-typing rule, which the
            // picker (deduce_expressions.cpp's `infer_type`) asks too.
            const std::optional<target::IntKind> k =
                semantics::integer_literal_kind_of(
                    *e, st.target_info());
            if (!k) return false;
            out = Arith::integer(*k);
            return true;
        }
        case NodeKind::FloatLit:
            if (!e->ud_suffix.empty()) return false;
            if (e->keyword_id == KeywordId::Float) {
                out = Arith::floating();
                return true;
            }
            if (e->keyword_id == KeywordId::Double && e->type_modifiers == 0) {
                out = Arith::dbl();
                return true;
            }
            return false;   // `long double`
        case NodeKind::CharLit:
            if (!e->ud_suffix.empty()) return false;
            out = Arith::integer(semantics::character_literal_kind_of(*e));
            return true;
        case NodeKind::BoolLit:
            out = Arith::integer(target::IntKind::Bool);
            return true;
        case NodeKind::NameRef: {
            if (e->text.empty()) return false;
            LookupRequest req;
            req.path.push_back(e->text);
            req.from_scope = from;
            req.kind = LookupKind::Ordinary;
            // [basic.scope.pdecl]/1 (#2612): a variable declared LATER in
            // the block is not the one this name denotes here — the outer
            // one is (#2573 review r25: `f(x)` before a later `long x`
            // names the global int). The resolver's pin asks the same
            // lookup, so the validator judges the variable the program
            // actually uses.
            apply_global_qualifier(st, *e, req);
            LookupResult res = lookup_declared_before(st, req, e->tu_order);
            if (!res.found_any() || res.is_ambiguous) return false;
            if (res.candidates.size() != 1) return false;
            const Declaration* var = res.candidates[0];
            if (!var || var->kind != DeclKind::Variable) return false;
            if (var->is_dependent || var->is_template) return false;
            const Node* d = var->ast_node;
            if (!d) return false;
            // What `lookup_declared_before` still hands back from after
            // the use is its one-sided fallback (nothing at all was
            // declared before it) or a later NAMESPACE-scope variable,
            // which it does not cut: no verdict on an argument the
            // program cannot name there.
            if (d->tu_order != 0 && e->tu_order != 0 && d->tu_order > e->tu_order
                && var->owning_scope && var->owning_scope->kind != ScopeKind::Class) {
                return false;
            }
            if (d->kind != NodeKind::VarDecl && d->kind != NodeKind::ParamDecl) {
                return false;
            }
            if (d->children.empty()) return false;
            // [class.member.lookup]: a name used inside a class is looked
            // up in the class and its bases before any enclosing scope. This
            // pass runs before `instantiate_all`, so a base the walk cannot
            // read yet — a template-id such as `B<int>` (recorded as its
            // primary), a specialisation, a dependent or unresolved base —
            // may declare the name, and the ordinary lookup above steps past
            // it to an outer variable (t6s6 review8 tb2: `struct D : B<int>
            // { D() : v(f(x)) {} };` was refused as ambiguous with the
            // base's `int x` meant). A plain base with a built scope IS
            // searched by that lookup, so a class whose bases are all plain
            // is still judged (review8 r2 k13: `struct D : B {}` keeps its
            // diagnosis). A hoisted closure class continues at the block
            // the lambda was written in (`lambda_enclosing`, as lookup
            // does — tb13); the edge is taken WITHOUT lookup's capture /
            // declared-after rules (lookup.h `LambdaEdgeWalk`), which can
            // only make this walk cross more classes and so decline more.
            // A closure written outside every block (a default member
            // initializer, a mem-initializer, a default argument) continues
            // at the class it was written in (`ClosureHomes`, r2 n15e-h).
            if (var->owning_scope) {
                for (const Scope* sc = from; sc && sc != var->owning_scope;) {
                    const Scope* next = sc->parent;
                    if (sc->kind == ScopeKind::Class) {
                        if (!sc->owning_decl
                            || !bases_readable(sc->owning_decl, e->text, st)) {
                            return false;
                        }
                        // The class home is the innermost: a lambda in a
                        // LOCAL class's member initializer also has a
                        // `lambda_enclosing` block outside that class
                        // (r3 c1 / c18).
                        auto h = homes.find(sc->owning_decl->name);
                        if (h != homes.end()) {
                            next = h->second;
                        } else if (sc->lambda_enclosing) {
                            next = sc->lambda_enclosing;
                        }
                    }
                    sc = next;
                }
            }
            return classify_arith(peel_cv(d->children[0].get()), out);
        }
        default:
            return false;
    }
}

enum class ParamScan {
    Ok,          // parameter types recovered, arity matches
    NotViable,   // well-formed but cannot take `argc` arguments
    Bail,        // a shape this pass refuses to reason about
};

ParamScan param_types(const Node& plist, std::size_t argc,
                      std::vector<Arith>& out) {
    out.clear();
    for (const auto& c : plist.children) {
        if (!c) return ParamScan::Bail;
        // `...` and default arguments both decouple the parameter count
        // from the argument count; neither is judged.
        if (c->kind == NodeKind::VariadicEllipsis) return ParamScan::Bail;
        if (c->kind != NodeKind::ParamDecl) return ParamScan::Bail;
        if (c->is_pack) return ParamScan::Bail;
        if (c->children.empty() || c->children.size() > 2) {
            return ParamScan::Bail;
        }
        if (c->children.size() == 2
            && (!c->children[1]
                || c->children[1]->kind != NodeKind::NameRef)) {
            return ParamScan::Bail;   // second child is a default argument
        }
        Arith a;
        if (!classify_arith(peel_cv(c->children[0].get()), a)) {
            return ParamScan::Bail;
        }
        out.push_back(a);
    }
    return out.size() == argc ? ParamScan::Ok : ParamScan::NotViable;
}

struct Candidate {
    const Node* ast_node = nullptr;
    std::vector<Arith> params;
    std::vector<int> ranks;
};

// [over.match.best]/2: `a` is a better function than `b` when its
// conversion sequence is not worse for any argument and strictly better
// for at least one.
bool better(const Candidate& a, const Candidate& b) {
    bool strictly_better = false;
    for (std::size_t i = 0; i < a.ranks.size(); ++i) {
        if (a.ranks[i] > b.ranks[i]) return false;
        if (a.ranks[i] < b.ranks[i]) strictly_better = true;
    }
    return strictly_better;
}

// The argument types of one call, or "not judgeable". Read BEFORE the
// callee's overload set: `lookup` hands back a view into scratch storage,
// so the candidate list must be taken after the last per-argument lookup.
bool collect_args(const Node& arglist, Scope* s, const SymbolTable& st,
                  const ClosureHomes& homes,
                  std::vector<Arith>& args) {
    for (const auto& a : arglist.children) {
        if (!a) return false;
        Arith t;
        if (!arg_type(a.get(), s, st, homes, t)) return false;
        args.push_back(t);
    }
    return !args.empty();   // no arguments, no conversions to disagree about
}

// The shape gate every judged declaration must pass: a plain, non-template
// function with an AST node to read a parameter list off.
bool judgeable_function(const Declaration* d) {
    return d && d->kind == DeclKind::Function && !d->is_template
           && !d->is_dependent && !d->is_specialization && !d->is_deleted
           && !d->is_compiler_builtin && d->ast_node
           && (d->ast_node->kind == NodeKind::FuncDef
               || d->ast_node->kind == NodeKind::FuncDecl);
}

// Ranks `decls` — already gated by the caller as one complete, comparable
// overload set — against `args`: true when the set has no single best
// candidate. One unreadable parameter list disqualifies the whole set
// (false): the member this pass cannot rank might have been the one that
// ordered the call.
bool no_single_best(const std::vector<Arith>& args,
                    const std::vector<const Declaration*>& decls,
                    const target::TargetInfo& ti) {
    std::vector<Candidate> cands;
    for (const Declaration* d : decls) {
        const Node* n = d->ast_node;
        const Node* plist = nullptr;
        for (const auto& c : n->children) {
            if (c && c->kind == NodeKind::ParamList) {
                plist = c.get();
                break;
            }
        }
        if (!plist) return false;

        Candidate cand;
        cand.ast_node = n;
        switch (param_types(*plist, args.size(), cand.params)) {
            case ParamScan::Bail:      return false;
            case ParamScan::NotViable: continue;
            case ParamScan::Ok:        break;
        }
        // A redeclaration of a candidate already collected — the same AST
        // node (the symbol table also registers a bare-name shadow decl)
        // or the same signature — is not a second overload.
        bool duplicate = false;
        for (const Candidate& seen : cands) {
            if (seen.ast_node == cand.ast_node || seen.params == cand.params) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        for (std::size_t i = 0; i < args.size(); ++i) {
            cand.ranks.push_back(ics_rank(args[i], cand.params[i], ti));
        }
        cands.push_back(std::move(cand));
    }
    if (cands.size() < 2) return false;

    std::size_t winners = 0;
    for (std::size_t i = 0; i < cands.size(); ++i) {
        bool beats_all = true;
        for (std::size_t j = 0; j < cands.size(); ++j) {
            if (i != j && !better(cands[i], cands[j])) {
                beats_all = false;
                break;
            }
        }
        if (beats_all) ++winners;
    }
    return winners != 1;
}

// Reports the call at `where` when `no_single_best` proves it ambiguous.
void judge(const Node& where, std::string_view name,
           const std::vector<Arith>& args,
           const std::vector<const Declaration*>& decls, Diagnostics& diag, const target::TargetInfo& ti) {
    if (!no_single_best(args, decls, ti)) return;
    diag.error(loc_of(where),
               "call to '" + std::string(name) + "' is ambiguous");
}

// The gate on the declarations class member lookup found for `obj.g(…)`
// (see `check_member_call`): every one a judgeable non-static member of
// one cv-qualification, none ref-qualified or `volatile`. False: not
// judged.
bool member_set_judgeable(const std::vector<const Declaration*>& found,
                          std::vector<const Declaration*>& decls) {
    if (found.size() < 2) return false;
    for (const Declaration* d : found) {
        if (!judgeable_function(d)) return false;
        // A static member has no implicit object argument, so it does not
        // rank against the rest of the set on equal terms; a cv-qualifier
        // mismatch gives the set two different object-argument sequences.
        if (d->is_static_member) return false;
        if (d->is_const_method != found[0]->is_const_method) return false;
        // A ref-qualified (`&` / `&&`, the FuncDef's punct_id) or
        // `volatile` member makes the implicit object argument's
        // viability and rank depend on the receiver's value category and
        // cv, which this pass does not model: `g(int) &&` is not viable
        // on an lvalue at all. The set is not judged (#2573 review).
        if (d->ast_node->punct_id == PunctuatorId::Amp
            || d->ast_node->punct_id == PunctuatorId::LogicalAnd
            || d->ast_node->is_volatile_method) {
            return false;
        }
        decls.push_back(d);
    }
    return true;
}

// The gate on the visible non-member candidates of `f(…)` (see
// `check_call`). False: not judged.
bool free_set_judgeable(const std::vector<const Declaration*>& visible,
                        std::vector<const Declaration*>& decls) {
    for (const Declaration* d : visible) {
        if (!judgeable_function(d)) return false;
        if (d->is_static_member) return false;
        // A member function reached by unqualified lookup brings an
        // implicit object argument and access control into the ranking.
        if (d->access != Declaration::Access::Unspecified) return false;
        if (!d->owning_scope
            || (d->owning_scope->kind != ScopeKind::Namespace
                && d->owning_scope->kind != ScopeKind::Global)) {
            return false;
        }
        decls.push_back(d);
    }
    return true;
}

// `obj.g(a, b)` / `p->g(a, b)`. The candidate set is the receiver class's
// own declarations of the name ([class.member.lookup]) — the receiver must
// therefore be a base-less, non-template class, so that set is complete.
// Every candidate is a non-static member with the same cv-qualification,
// which makes the implicit object argument's conversion sequence identical
// across the set and leaves the written arguments to order the call.
void check_member_call(const Node& access, const Node& arglist, Scope* s,
                       const ClosureHomes& homes,
                       SymbolTable& st, Diagnostics& diag) {
    const bool arrow = access.punct_id == PunctuatorId::Arrow;
    if (!arrow && access.punct_id != PunctuatorId::Dot) return;
    if (access.children.size() < 2) return;
    const Node* obj = access.children[0].get();
    const Node* member = access.children[1].get();
    if (!obj || !member) return;
    if (member->kind != NodeKind::NameRef || member->text.empty()) return;
    // A `__`-spelled name is a synthesised receiver or an intrinsic, whose
    // parameter list does not model the real calling convention.
    if (is_synthesised_name(member->text)) return;
    if (obj->kind == NodeKind::NameRef && is_synthesised_name(obj->text)) {
        return;
    }

    std::vector<Arith> args;
    if (!collect_args(arglist, s, st, homes, args)) return;

    const Declaration* cls = object_class(st, *obj, s, arrow);
    if (!cls || cls->is_template) return;
    if (has_base(*cls)) return;
    const Scope* body = class_scope_of(*cls);
    if (!body) return;
    const std::vector<Declaration*>* found = body->find_direct(member->text);
    if (!found) return;

    const std::vector<const Declaration*> set(found->begin(), found->end());
    std::vector<const Declaration*> decls;
    if (!member_set_judgeable(set, decls)) return;
    judge(*member, member->text, args, decls, diag, st.target_info());
}

void check_call(const Node& call, Scope* s, const ClosureHomes& homes,
                SymbolTable& st,
                Diagnostics& diag) {
    if (call.children.size() < 2) return;
    const Node* callee = call.children[0].get();
    const Node* arglist = call.children[1].get();
    if (!callee || !arglist) return;
    if (arglist->kind != NodeKind::ArgList) return;
    if (callee->kind == NodeKind::MemberAccess) {
        check_member_call(*callee, *arglist, s, homes, st, diag);
        return;
    }
    if (callee->kind != NodeKind::NameRef || callee->text.empty()) return;
    // `::f(x)`: the picker looks it up from the global scope, unfiltered.
    // Not modelled here.
    if (is_global_qualified_name(*callee)) return;

    std::vector<Arith> args;
    if (!collect_args(*arglist, s, st, homes, args)) return;

    // The picker's candidate set, by the picker's own two steps
    // (overload_calls.cpp `resolve_call`): unqualified lookup as seen FROM THE
    // CALL (`lookup_visible_at`: a namespace whose every declaration of
    // the name comes later has not declared it yet), then #682's
    // `drop_declarations_after` — a namespace-scope overload declared
    // after the call is not a candidate ([basic.lookup.unqual]/1,
    // [basic.scope.pdecl]). ADL adds nothing: every argument judged here
    // is of a fundamental type, which has no associated namespace
    // ([basic.lookup.argdep]/3). This pass once ranked every overload in
    // the namespace, later ones included (#2573 review: r2, n2, n3).
    LookupRequest req;
    req.path.push_back(callee->text);
    req.from_scope = s;
    req.kind = LookupKind::Ordinary;
    apply_global_qualifier(st, *callee, req);
    LookupResult res = lookup_visible_at(st, req, callee->tu_order);
    if (!res.found_any() || res.is_ambiguous) return;

    std::vector<const Declaration*> visible;
    for (const Declaration* d : res.candidates) {
        if (!judgeable_function(d)) return;
        visible.push_back(d);
    }
    drop_declarations_after(visible, *callee);

    std::vector<const Declaration*> decls;
    if (!free_set_judgeable(visible, decls)) return;
    judge(*callee, callee->text, args, decls, diag, st.target_info());
}

// The signature of a plain function DEFINITION when every parameter and
// the return type are fundamental arithmetic types (or the return type is
// `void`); false for anything else. Two signatures that compare equal
// are the SAME function type, so no destination type can tell the two
// functions apart ([over.over]/1 needs the target to MATCH exactly one).
bool arith_signature(const Node& fn, std::vector<Arith>& params, int& ret) {
    if (fn.kind != NodeKind::FuncDef || fn.children.size() < 4) return false;
    const Node* rt = peel_cv(fn.children[0].get());
    const Node* plist = fn.children[2].get();
    const Node* body = fn.children[3].get();
    if (!rt || !plist || plist->kind != NodeKind::ParamList) return false;
    if (!body || body->kind != NodeKind::Block) return false;
    Arith a;
    if (classify_arith(rt, a)) {
        ret = a.id();
    } else if (rt->kind == NodeKind::BuiltinType
               && rt->keyword_id == KeywordId::Void && rt->type_modifiers == 0) {
        ret = -1;
    } else {
        return false;
    }
    return param_types(*plist, plist->children.size(), params) == ParamScan::Ok;
}

// `&g` where unqualified lookup finds two or more DIFFERENT functions
// that all have the SAME type (two using-declarations bringing
// `a::g` and `b::g` into one scope, #1411 round 2). [over.over]/1 selects
// the function whose type matches the target; with every candidate of one
// type, whatever the target, either none or all of them match, so the
// address is ill-formed (clang: "address of overloaded function 'g' is
// ambiguous"). One-sided gates: every candidate is a plain non-template
// namespace-scope function DEFINITION (so two distinct AST nodes are two
// distinct entities — two definitions of one `extern "C"` function would
// be an ODR violation anyway); at least two distinct definitions, from
// at least two distinct namespaces (a same-namespace pair is a
// redefinition, another pass's business); and every signature is built
// from fundamental arithmetic types only and compares equal — any other
// shape (an overload set a target type CAN resolve, a template, a
// class-typed parameter) is left alone. A using-directive's names reach
// the candidate list only where [namespace.udir]/2 puts them — the
// nearest enclosing namespace containing the directive and the nominee
// (lookup.cpp walk_chain, #1716) — so c4rv-o's `namespace m { int g();
// using namespace a; … &g … }` finds `m::g` alone, which hides `a::g`.
void check_address_of_overload_set(const Node& unary, Scope* s,
                                   SymbolTable& st, Diagnostics& diag) {
    if (unary.punct_id != PunctuatorId::Amp || unary.children.size() != 1) return;
    const Node* name = unary.children[0].get();
    if (!name || name->kind != NodeKind::NameRef || name->text.empty()) return;
    LookupRequest req;
    req.path.push_back(name->text);
    req.from_scope = s;
    req.kind = LookupKind::Ordinary;
    apply_global_qualifier(st, *name, req);
    LookupResult res = lookup_declared_before(st, req, name->tu_order);   // #2612
    if (!res.found_any() || res.is_ambiguous) return;

    std::vector<const Node*> defs;
    std::vector<const Scope*> homes;
    std::vector<Arith> first_params;
    int first_ret = 0;
    for (const Declaration* d : res.candidates) {
        if (!judgeable_function(d)) return;
        if (d->is_static_member) return;
        if (d->access != Declaration::Access::Unspecified) return;
        if (!d->owning_scope
            || (d->owning_scope->kind != ScopeKind::Namespace
                && d->owning_scope->kind != ScopeKind::Global)) {
            return;
        }
        std::vector<Arith> params;
        int ret = 0;
        if (!arith_signature(*d->ast_node, params, ret)) return;
        if (defs.empty()) {
            first_params = params;
            first_ret = ret;
        } else if (params != first_params || ret != first_ret) {
            return;   // a target type can select among these
        }
        bool seen = false;
        for (const Node* x : defs) seen = seen || x == d->ast_node;
        if (seen) continue;
        defs.push_back(d->ast_node);
        // The definition's HOME namespace: the scope its own function
        // scope hangs off, not the using-declaration's shadow scope.
        const Scope* home = nullptr;
        if (const Scope* fs = st.scope_for(d->ast_node)) home = fs->parent;
        if (!home) return;
        homes.push_back(home);
    }
    if (defs.size() < 2) return;
    for (std::size_t i = 0; i < homes.size(); ++i) {
        for (std::size_t j = i + 1; j < homes.size(); ++j) {
            if (homes[i] == homes[j]) return;
        }
    }
    diag.error(loc_of(*name), "address of overloaded function '"
                                  + std::string(name->text)
                                  + "' is ambiguous");
}

void walk(Node& n, Scope* current, const ClosureHomes& homes, SymbolTable& st,
          Diagnostics& diag) {
    // Inside a template the same call would be judged here and again on
    // every instantiation, and two-phase lookup can widen the candidate
    // set at instantiation time. Left alone entirely.
    if (n.kind == NodeKind::TemplateDecl) return;

    Scope* child_scope = current;
    if (Scope* s = st.scope_for(&n)) child_scope = s;

    if (n.kind == NodeKind::CallExpr) check_call(n, child_scope, homes, st, diag);
    if (n.kind == NodeKind::UnaryOp) {
        check_address_of_overload_set(n, child_scope, st, diag);
    }

    for (auto& c : n.children) {
        if (c) walk(*c, child_scope, homes, st, diag);
    }
}

}  // namespace

void validate_ambiguous_calls(SymbolTable& st, Diagnostics& diag, Node& root) {
    ClosureHomes homes;
    collect_closure_homes(root, nullptr, false, st, homes);
    walk(root, &st.root(), homes, st, diag);
}

// #2895 — see the header.
bool arithmetic_call_provably_ambiguous(
        const std::vector<const Declaration*>& candidates,
        const Declaration* member_of,
        const std::vector<const Node*>& arg_types,
        const target::TargetInfo& ti) {
    std::vector<Arith> args;
    for (const Node* t : arg_types) {
        // An expression has no reference type ([expr.type]/1), and a
        // by-value parameter ignores the argument's cv and category.
        if (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) {
            t = t->children[0].get();
        }
        Arith a;
        if (!t || !classify_arith(peel_cv(t), a)) return false;
        args.push_back(a);
    }
    if (args.empty()) return false;
    std::vector<const Declaration*> decls;
    if (member_of) {
        if (member_of->is_template || has_base(*member_of)) return false;
        if (!member_set_judgeable(candidates, decls)) return false;
    } else {
        // `A::sf(…)` over static members only: no candidate has an
        // implicit object argument to rank, so the written arguments
        // alone order the call, as for namespace-scope functions.
        bool all_static = !candidates.empty();
        for (const Declaration* d : candidates) {
            if (!judgeable_function(d) || !d->is_static_member) {
                all_static = false;
                break;
            }
        }
        if (all_static) {
            decls = candidates;
        } else if (!free_set_judgeable(candidates, decls)) {
            return false;
        }
    }
    return no_single_best(args, decls, ti);
}
